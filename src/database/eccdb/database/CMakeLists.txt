# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

eccdb_core_module(eccdb_database_owner
  Database.cpp
)
add_library(EccDB::database ALIAS eccdb_database_owner)
set_target_properties(eccdb_database_owner_objects PROPERTIES EXPORT_NAME database)
eccdb_storage_target(eccdb_database_owner_objects)
target_link_libraries(eccdb_database_owner_objects
  PUBLIC
    eccdb_service_objects
  PRIVATE
    eccdb_binary_export_objects
    eccdb_binary_import_objects
    eccdb_def_export_objects
)

if(TARGET eccdb_lef_import_objects AND TARGET eccdb_def_import_objects)
  target_compile_definitions(eccdb_database_owner_objects PRIVATE ECCDB_HAS_LEF_DEF=1)
  target_link_libraries(eccdb_database_owner_objects PRIVATE eccdb_lef_import_objects eccdb_def_import_objects)
else()
  target_compile_definitions(eccdb_database_owner_objects PRIVATE ECCDB_HAS_LEF_DEF=0)
endif()

if(TARGET verilog)
  target_compile_definitions(eccdb_database_owner_objects PRIVATE ECCDB_HAS_VERILOG=1)
  target_link_libraries(eccdb_database_owner_objects PRIVATE eccdb_verilog_import_objects)
else()
  target_compile_definitions(eccdb_database_owner_objects PRIVATE ECCDB_HAS_VERILOG=0)
endif()

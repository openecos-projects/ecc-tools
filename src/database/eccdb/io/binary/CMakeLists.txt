# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

eccdb_core_module(eccdb_binary_persistence
  BinaryFormat.cpp
  BinaryPayload.cpp
  LibraryArchive.cpp
)
eccdb_storage_target(eccdb_binary_persistence_objects)
set_target_properties(eccdb_binary_persistence_objects PROPERTIES EXPORT_NAME binary_persistence)
target_link_libraries(eccdb_binary_persistence_objects
  PUBLIC
    eccdb_boost_pfr
    eccdb_design_objects
    eccdb_entt
    eccdb_library_objects
    eccdb_tech_database_objects
)

eccdb_core_module(eccdb_binary_import
  BinaryDatabaseImporter.cpp
)
eccdb_storage_target(eccdb_binary_import_objects)
set_target_properties(eccdb_binary_import_objects PROPERTIES EXPORT_NAME binary_import)
target_link_libraries(eccdb_binary_import_objects PUBLIC eccdb_binary_persistence_objects PRIVATE eccdb_session_objects)

eccdb_core_module(eccdb_binary_export
  BinaryDatabaseExporter.cpp
)
eccdb_storage_target(eccdb_binary_export_objects)
set_target_properties(eccdb_binary_export_objects PROPERTIES EXPORT_NAME binary_export)
target_link_libraries(eccdb_binary_export_objects PUBLIC eccdb_binary_persistence_objects)

add_subdirectory(v3)

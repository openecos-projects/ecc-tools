# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

eccdb_core_module(eccdb_def_export
  DefDesignExporter.cpp
  detail/DefFloorplanExport.cpp
  detail/DefRoutingExport.cpp
  detail/GzipDefOutput.cpp
)
eccdb_storage_target(eccdb_def_export_objects)
set_target_properties(eccdb_def_export_objects PROPERTIES EXPORT_NAME def_export)
target_link_libraries(eccdb_def_export_objects
  PUBLIC
    eccdb_design_objects
    eccdb_service_objects
  PRIVATE
    ZLIB::ZLIB
)

if(TARGET def)
  eccdb_core_module(eccdb_def_import
    DefDesignImporter.cpp
    detail/DefParserMutex.cpp
    detail/DefPlacementImport.cpp
    detail/DefRoutingImport.cpp
    detail/GzipDefInput.cpp
  )
  eccdb_storage_target(eccdb_def_import_objects)
  set_target_properties(eccdb_def_import_objects PROPERTIES EXPORT_NAME def_import)
  target_link_libraries(eccdb_def_import_objects
    PUBLIC
      eccdb_design_objects
      eccdb_service_objects
    PRIVATE
      def
      ZLIB::ZLIB
  )
endif()

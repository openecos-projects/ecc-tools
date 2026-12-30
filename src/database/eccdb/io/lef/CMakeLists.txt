# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

eccdb_core_module(eccdb_lef_export
  AbstractLefExporter.cpp
  detail/AbstractPinAntenna.cpp
  detail/AbstractPowerGrid.cpp
  LefExportFormat.cpp
  LefLibraryExporter.cpp
  LefTechExporter.cpp
  detail/LefTechCutLayerExporter.cpp
  detail/LefTechLayerExporter.cpp
  detail/LefTechRoutingLayerExporter.cpp
)
eccdb_storage_target(eccdb_lef_export_objects)
set_target_properties(eccdb_lef_export_objects PROPERTIES EXPORT_NAME lef_export)
target_link_libraries(eccdb_lef_export_objects
  PUBLIC
    eccdb_library_objects
    eccdb_design_objects
    eccdb_tech_database_objects
    eccdb_service_objects
)

if(TARGET lef)
  eccdb_core_module(eccdb_lef_import
    LefCombinedImporter.cpp
    detail/LefImport.cpp
    LefLibraryImporter.cpp
    detail/LefLibraryPinGeometry.cpp
    LefTechImporter.cpp
    detail/LefParserMutex.cpp
    detail/LefTechCutLayerProperties.cpp
    detail/LefTechImportCommit.cpp
    detail/LefTechLayerImport.cpp
    detail/LefTechLayerProperties.cpp
    detail/LefTechLayerRules.cpp
    detail/LefTechObjects.cpp
  )
  eccdb_storage_target(eccdb_lef_import_objects)
  set_target_properties(eccdb_lef_import_objects PROPERTIES EXPORT_NAME lef_import)
  target_link_libraries(eccdb_lef_import_objects
    PUBLIC
      eccdb_library_objects
      eccdb_tech_database_objects
      eccdb_service_objects
    PRIVATE
      lef
  )
endif()

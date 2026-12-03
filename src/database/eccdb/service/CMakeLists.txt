# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

eccdb_core_module(eccdb_context context/DatabaseContext.cpp)
eccdb_storage_target(eccdb_context_objects)
set_target_properties(eccdb_context_objects PROPERTIES EXPORT_NAME context)
target_include_directories(eccdb_context_objects
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb/service>
)
target_link_libraries(eccdb_context_objects PUBLIC eccdb_design_objects eccdb_tech_database_objects eccdb_library_objects)

eccdb_core_module(eccdb_service
  antenna/AntennaService.cpp
  instance/InstanceService.cpp
  constraint/ConstraintService.cpp
  floorplan/FloorplanService.cpp
  connectivity/ConnectivityService.cpp
  geometry/GeometryQueryService.cpp
  geometry/GeometryPayloadService.cpp
  geometry/GeometryOccurrenceService.cpp
  geometry/GeometryHitTestService.cpp
  geometry/GeometryEditService.cpp
  geometry/GeometryMutation.cpp
  geometry/PhysicalDesignService.cpp
  geometry/PhysicalDesignNetQueries.cpp
  geometry/PhysicalDesignGeometry.cpp
  routing/RoutingService.cpp
)
eccdb_storage_target(eccdb_service_objects)
set_target_properties(eccdb_service_objects PROPERTIES EXPORT_NAME service)
target_include_directories(eccdb_service_objects
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb/service>
)
target_link_libraries(eccdb_service_objects PUBLIC eccdb_context_objects eccdb_design_objects eccdb_tech_database_objects eccdb_library_objects)

# The structural Verilog importer is kept in a small optional target.  Making
# it separate avoids exporting the legacy Flex/Bison parser as a transitive
# dependency of the standalone EccDB service SDK.
if(TARGET verilog)
  eccdb_core_module(eccdb_verilog_import
    import/verilog/VerilogNetlistImportService.cpp
  )
  eccdb_storage_target(eccdb_verilog_import_objects)
  set_target_properties(eccdb_verilog_import_objects PROPERTIES EXPORT_NAME verilog_import)
  target_link_libraries(eccdb_verilog_import_objects PRIVATE eccdb_service_objects verilog)
endif()

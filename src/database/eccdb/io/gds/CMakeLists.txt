if(NOT TARGET ecc_gds_writer)
  add_subdirectory("${ECCDB_ECC_TOOLS_ROOT}/src/database/gds_writer"
                   "${CMAKE_CURRENT_BINARY_DIR}/writer")
endif()

eccdb_core_module(eccdb_gds_export GdsDesignExporter.cpp)
eccdb_storage_target(eccdb_gds_export_objects)
set_target_properties(eccdb_gds_export_objects PROPERTIES EXPORT_NAME gds_export)
target_link_libraries(eccdb_gds_export_objects PUBLIC eccdb_service_objects PRIVATE ecc_gds_writer)

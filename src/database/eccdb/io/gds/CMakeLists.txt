if(NOT TARGET ecc_gds_writer)
  add_subdirectory("${ECCDB_ECC_TOOLS_ROOT}/src/database/gds_writer"
                   "${CMAKE_CURRENT_BINARY_DIR}/writer")
endif()

add_library(eccdb_gds_export SHARED GdsDesignExporter.cpp)
eccdb_storage_target(eccdb_gds_export)
set_target_properties(eccdb_gds_export PROPERTIES EXPORT_NAME gds_export)
target_link_libraries(eccdb_gds_export PUBLIC eccdb_service PRIVATE ecc_gds_writer)

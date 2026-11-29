if(NOT TARGET geometry_data)
  add_subdirectory("${ECCDB_ECC_TOOLS_ROOT}/src/database/data/geometry" "${CMAKE_CURRENT_BINARY_DIR}/format")
endif()

eccdb_core_module(eccdb_legacy_view
  EccdbLegacyViewExporter.cpp
  LegacyViewMetadataWriter.cpp
  LegacyViewWriter.cpp
)
eccdb_storage_target(eccdb_legacy_view_objects)
target_include_directories(eccdb_legacy_view_objects PRIVATE "${ECCDB_ECC_TOOLS_ROOT}/src/third_party/json")
target_link_libraries(eccdb_legacy_view_objects PRIVATE geometry_data eccdb_thumbnail_objects eccdb_entt eccdb_boost_pfr)
target_link_libraries(eccdb_core_shared PRIVATE geometry_data)

# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

eccdb_core_module(eccdb_geometry
  geometry/PolygonRectDecomposer.cpp
  common/SymbolTable.cpp
)
eccdb_storage_target(eccdb_geometry_objects)
target_link_libraries(eccdb_geometry_objects PUBLIC eccdb_entt)
target_link_libraries(eccdb_geometry_objects PRIVATE eccdb_boost_pfr)
set_target_properties(eccdb_geometry_objects PROPERTIES EXPORT_NAME geometry)

add_subdirectory(tech)
add_subdirectory(library)
add_subdirectory(design)

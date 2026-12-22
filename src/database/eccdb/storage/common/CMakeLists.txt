# SPDX-License-Identifier: MulanPSL-2.0

eccdb_core_module(eccdb_storage_base SymbolTable.cpp)
eccdb_storage_target(eccdb_storage_base_objects)
target_include_directories(eccdb_storage_base_objects PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/..>")
target_link_libraries(eccdb_storage_base_objects PUBLIC eccdb_entt)
set_target_properties(eccdb_storage_base_objects PROPERTIES EXPORT_NAME storage_base)

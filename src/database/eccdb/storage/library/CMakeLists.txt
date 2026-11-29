# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

cmake_minimum_required(VERSION 3.11)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(eccdb_library LANGUAGES CXX)
  enable_testing()
endif()

if(NOT TARGET eccdb_entt)
  add_library(eccdb_entt INTERFACE)
  target_compile_features(eccdb_entt INTERFACE cxx_std_20)
  target_include_directories(eccdb_entt
    SYSTEM
    INTERFACE
      "${CMAKE_CURRENT_LIST_DIR}/../../../../third_party/entt"
  )
endif()

if(NOT COMMAND eccdb_core_module)
  function(eccdb_core_module target)
    add_library(${target}_objects ${ARGN})
    add_library(${target} ALIAS ${target}_objects)
  endfunction()
endif()

if(NOT COMMAND eccdb_storage_target)
  function(eccdb_storage_target target_name)
    target_compile_features(${target_name} PUBLIC cxx_std_20)
  endfunction()
endif()

if(NOT TARGET eccdb_geometry)
  eccdb_core_module(eccdb_geometry
    "${CMAKE_CURRENT_LIST_DIR}/../geometry/PolygonRectDecomposer.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/../common/SymbolTable.cpp"
  )
  target_compile_features(eccdb_geometry_objects PUBLIC cxx_std_20)
  target_link_libraries(eccdb_geometry_objects PUBLIC eccdb_entt)
  target_include_directories(eccdb_geometry_objects
    PUBLIC
      "${CMAKE_CURRENT_LIST_DIR}/.."
  )
endif()

eccdb_core_module(eccdb_library
  LibraryStore.cpp
  common/LibraryGeometry.cpp
  cell_master/storage/CellMasterStorage.cpp
  master_port/storage/MasterPortStorage.cpp
  master_term/storage/MasterTermStorage.cpp
  site/storage/SiteStorage.cpp
)
eccdb_storage_target(eccdb_library_objects)
set_target_properties(eccdb_library_objects PROPERTIES EXPORT_NAME library)
target_include_directories(eccdb_library_objects
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/..>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb/storage>
)
target_link_libraries(eccdb_library_objects
  PUBLIC
    eccdb_entt
    eccdb_geometry_objects
)

if(NOT DEFINED ECCDB_BUILD_TESTS)
  option(ECCDB_BUILD_TESTS "Build ECCDB tests" ON)
endif()

# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

cmake_minimum_required(VERSION 3.20)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(eccdb_design LANGUAGES CXX)
  enable_testing()

  if(NOT DEFINED ECCDB_BUILD_TESTS)
    option(ECCDB_BUILD_TESTS "Build ECCDB tests" ON)
  endif()

  add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../library" "${CMAKE_CURRENT_BINARY_DIR}/library")
endif()

if(NOT COMMAND eccdb_core_module)
  function(eccdb_core_module target)
    add_library(${target}_objects ${ARGN})
    add_library(${target} ALIAS ${target}_objects)
  endfunction()
endif()

if(NOT TARGET eccdb_entt OR NOT TARGET eccdb_library)
  message(FATAL_ERROR "eccdb_design requires eccdb_entt and eccdb_library")
endif()

set(ECCDB_DESIGN_ENTITY_BITS "64" CACHE STRING
  "Design Entity storage width: 32 for compact mode or 64 for extended mode")
set_property(CACHE ECCDB_DESIGN_ENTITY_BITS PROPERTY STRINGS 32 64)

if(NOT ECCDB_DESIGN_ENTITY_BITS MATCHES "^(32|64)$")
  message(FATAL_ERROR "ECCDB_DESIGN_ENTITY_BITS must be 32 or 64")
endif()

eccdb_core_module(eccdb_design
  DesignStore.cpp
  common/DesignGeometryValidation.cpp
  geometry/DesignGeometryStorage.cpp
  geometry/DesignGeometrySpatialIndex.cpp
  geometry/DesignInstanceSpatialIndex.cpp
  geometry/DesignGeometryOverview.cpp
  constraint/storage/DesignConstraintStorage.cpp
  fill/storage/DesignFillStorage.cpp
  floorplan/storage/DesignFloorplanStorage.cpp
  global/storage/DesignGlobalStorage.cpp
  guide/storage/DesignGuideStorage.cpp
  netlist/storage/DesignNetlistStorage.cpp
  netlist/storage/DesignBlockTermStorage.cpp
  netlist/storage/DesignInstanceStorage.cpp
  netlist/storage/DesignSpecialNetWildcard.cpp
  pin_access/storage/DesignPinAccessStorage.cpp
  routing/component/CompactWireBuffer.cpp
  routing/component/WireRouting.cpp
  routing/storage/DesignRoutingStorage.cpp
  routing/storage/DesignNetGeometryStorage.cpp
  routing/storage/DesignRoutingBounds.cpp
  routing/storage/DesignRoutingDefinitions.cpp
  routing/view/WireRoutingView.cpp
)
target_compile_features(eccdb_design_objects PUBLIC cxx_std_20)
set_target_properties(eccdb_design_objects PROPERTIES EXPORT_NAME design)
target_include_directories(eccdb_design_objects
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/..>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb/storage>
)
target_compile_definitions(eccdb_design_objects
  PUBLIC
    ECCDB_DESIGN_ENTITY_BITS=${ECCDB_DESIGN_ENTITY_BITS}
)
target_link_libraries(eccdb_design_objects
  PUBLIC
    eccdb_entt
    eccdb_library_objects
    eccdb_boost_pfr
)

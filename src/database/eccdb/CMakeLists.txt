# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not supported. Configure from a separate build directory.")
endif()

set(ECCDB_STANDALONE OFF)
set(ECCDB_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}")
# The native Database owner is shared even when the surrounding project uses
# static targets. Its private dependency closure must therefore be
# position independent.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  set(ECCDB_STANDALONE ON)
  project(eccdb LANGUAGES C CXX)
  enable_testing()
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# Boost is a project-provided header dependency. PFR is consumed from the
# system Boost installation together with the other Boost headers used by the
# eccdb (Polygon, Spirit, and Variant).
find_package(Boost 1.75 REQUIRED)

get_filename_component(_eccdb_default_ecc_tools_root
  "${CMAKE_CURRENT_LIST_DIR}/../../.."
  ABSOLUTE
)
set(ECCDB_ECC_TOOLS_ROOT "${_eccdb_default_ecc_tools_root}" CACHE PATH
    "Path to the ecc-tools source tree")

function(eccdb_storage_target target_name)
  target_compile_features(${target_name} PUBLIC cxx_std_20)
  target_include_directories(${target_name}
    PUBLIC
      $<BUILD_INTERFACE:${ECCDB_SOURCE_DIR}>
      $<BUILD_INTERFACE:${ECCDB_SOURCE_DIR}/storage>
      $<BUILD_INTERFACE:${ECCDB_SOURCE_DIR}/service>
      $<BUILD_INTERFACE:${ECCDB_SOURCE_DIR}/io>
      $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
      $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb>
      $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb/storage>
      $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb/service>
      $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb/io>
  )
endfunction()

set(ECCDB_TEST_DATA_ROOT "${ECCDB_ECC_TOOLS_ROOT}" CACHE PATH
    "Path containing the scripts/foundry and scripts/design test corpora")

option(ECCDB_STANDALONE_LEF_DEF
  "In a standalone configure, build the SI2 parsers and LEF/DEF differential tests"
  OFF
)
if(ECCDB_STANDALONE AND ECCDB_STANDALONE_LEF_DEF)
  include(cmake/StandaloneDependencies.cmake)
  eccdb_add_standalone_lef_def_dependencies()
endif()

add_library(eccdb_entt INTERFACE)
target_compile_features(eccdb_entt INTERFACE cxx_std_20)
target_include_directories(eccdb_entt
  SYSTEM
  INTERFACE
    $<BUILD_INTERFACE:${ECCDB_ECC_TOOLS_ROOT}/src/third_party/entt>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb/third_party/entt>
)
set_target_properties(eccdb_entt PROPERTIES EXPORT_NAME entt)

add_library(eccdb_boost_pfr INTERFACE)
target_compile_features(eccdb_boost_pfr INTERFACE cxx_std_20)
set_target_properties(eccdb_boost_pfr PROPERTIES EXPORT_NAME boost_pfr)
# Hosts can define Boost::headers as an alias for a vendored subset (slang in
# OpenROAD does this). Resolve the actual PFR headers without exporting that
# host target or a build-machine include path into the installed SDK.
find_path(ECCDB_BOOST_INCLUDE_DIR NAMES boost/pfr.hpp
  HINTS ${Boost_INCLUDE_DIRS} REQUIRED)
mark_as_advanced(ECCDB_BOOST_INCLUDE_DIR)
target_include_directories(eccdb_boost_pfr SYSTEM INTERFACE
  $<BUILD_INTERFACE:${ECCDB_BOOST_INCLUDE_DIR}>)

set(_eccdb_default_build_tests ON)
set(_eccdb_default_install_sdk ON)
if("${SKBUILD}" STREQUAL "2")
  # A wheel ships the runtime extension, not the native SDK or its test corpus.
  set(_eccdb_default_build_tests OFF)
  set(_eccdb_default_install_sdk OFF)
endif()
option(ECCDB_BUILD_TESTS "Build ECCDB tests" ${_eccdb_default_build_tests})
option(ECCDB_INSTALL_SDK "Install the native EccDB SDK and CMake package" ${_eccdb_default_install_sdk})
unset(_eccdb_default_build_tests)
unset(_eccdb_default_install_sdk)

if(ECCDB_STANDALONE AND ECCDB_STANDALONE_LEF_DEF AND NOT TARGET verilog)
  add_subdirectory("${ECCDB_ECC_TOOLS_ROOT}/src/database/parsers/verilog"
    "${CMAKE_CURRENT_BINARY_DIR}/standalone/verilog")
endif()

# Object modules use each other's compile requirements. The original target
# names are link interfaces so every consumer uses the same implementation.
add_library(eccdb_core_shared SHARED)
add_library(EccDB::internal_core ALIAS eccdb_core_shared)
set_target_properties(eccdb_core_shared PROPERTIES
  EXPORT_NAME internal_core OUTPUT_NAME eccdb_core VERSION 1.0.0 SOVERSION 1)
eccdb_storage_target(eccdb_core_shared)
target_link_libraries(eccdb_core_shared PUBLIC eccdb_entt eccdb_boost_pfr)
find_package(Threads REQUIRED)
target_link_libraries(eccdb_core_shared PRIVATE Threads::Threads)

function(eccdb_core_module target)
  add_library(${target}_objects OBJECT ${ARGN})
  add_library(${target} INTERFACE)
  target_link_libraries(${target} INTERFACE eccdb_core_shared)
  target_sources(eccdb_core_shared PRIVATE $<TARGET_OBJECTS:${target}_objects>)
  set_property(GLOBAL APPEND PROPERTY ECCDB_CORE_MODULES ${target})
endfunction()

add_subdirectory(storage)
add_subdirectory(service)

add_library(eccdb_core INTERFACE)
add_library(EccDB::core ALIAS eccdb_core)
set_target_properties(eccdb_core PROPERTIES EXPORT_NAME core)
target_link_libraries(eccdb_core INTERFACE eccdb_core_shared)

# Operation-facing EccDB adaptors live at the SDK boundary.  They are only
# meaningful in the full ecc-tools build, where the corresponding Operation
# targets are provided later by src/operation; the adaptor CMake file keeps
# those target names as explicit link dependencies.
add_subdirectory(adapters)

find_package(ZLIB REQUIRED)
add_subdirectory(io/binary)
add_subdirectory(io/lef)
add_subdirectory(io/def)
add_subdirectory(io/gds)
add_subdirectory(io/tcl)
add_subdirectory(io/verilog)
add_subdirectory(session)
add_subdirectory(storage/design/hierarchy)
if(TARGET eccdb_verilog_import)
  target_link_libraries(eccdb_verilog_import_objects PRIVATE eccdb_hierarchy_objects)
endif()
add_subdirectory(database)

get_property(_eccdb_modules GLOBAL PROPERTY ECCDB_CORE_MODULES)
foreach(_target IN LISTS _eccdb_modules)
  get_target_property(_name ${_target}_objects EXPORT_NAME)
  if(_name)
    set_target_properties(${_target} PROPERTIES EXPORT_NAME "${_name}")
  endif()
endforeach()
target_compile_definitions(eccdb_core_shared PUBLIC ECCDB_DESIGN_ENTITY_BITS=${ECCDB_DESIGN_ENTITY_BITS})
target_link_libraries(eccdb_core_shared PRIVATE ZLIB::ZLIB ecc_gds_writer EccDBV3::xxhash)
foreach(_dependency IN ITEMS lef def verilog EccDBV3::zstd)
  if(TARGET ${_dependency})
    target_link_libraries(eccdb_core_shared PRIVATE ${_dependency})
  endif()
endforeach()
if(UNIX AND NOT APPLE)
  set(_eccdb_core_map "${ECCDB_SOURCE_DIR}/cmake/eccdb_core.map")
  target_link_options(eccdb_core_shared PRIVATE
    "LINKER:--version-script,${_eccdb_core_map}" "LINKER:--exclude-libs,ALL" "LINKER:-z,defs")
  set_property(TARGET eccdb_core_shared APPEND PROPERTY LINK_DEPENDS "${_eccdb_core_map}")
  set_target_properties(eccdb_core_shared PROPERTIES INSTALL_RPATH "$ORIGIN")
endif()

add_subdirectory(bindings/c)

add_library(eccdb_sdk INTERFACE)
add_library(EccDB::sdk ALIAS eccdb_sdk)
set_target_properties(eccdb_sdk PROPERTIES EXPORT_NAME sdk)
target_compile_features(eccdb_sdk INTERFACE cxx_std_20)
target_link_libraries(eccdb_sdk INTERFACE eccdb_c)
target_include_directories(eccdb_sdk INTERFACE
  $<BUILD_INTERFACE:${ECCDB_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${ECCDB_SOURCE_DIR}/bindings/c/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

if(ECCDB_BUILD_TESTS)
  add_library(eccdb_test_fixtures INTERFACE)
  target_include_directories(eccdb_test_fixtures INTERFACE "${ECCDB_SOURCE_DIR}/tests/common")
  target_compile_definitions(eccdb_test_fixtures INTERFACE
    ECCDB_FIXTURE_ROOT="${ECCDB_SOURCE_DIR}/tests/fixtures"
    ECCDB_GCD_INPUT_ROOT="${ECCDB_ECC_TOOLS_ROOT}/test/fixtures/gcd/v2/input"
  )

  if(ECCDB_STANDALONE)
    add_subdirectory(tests/package)
  endif()
  add_subdirectory(tests/session)
  add_subdirectory(tests/unit/hierarchy)
  add_subdirectory(tests/io/tcl)
  if(TARGET verilog)
    add_subdirectory(tests/io/verilog)
  endif()
  if(TARGET eccdb_lef_import)
    add_subdirectory(tests/io/lef)
  endif()
  add_subdirectory(tests/unit/geometry)
  add_subdirectory(tests/unified_geometry)
  add_subdirectory(tests/unit/design)
  add_subdirectory(tests/unit/tech)
  if(TARGET eccdb_binary_export AND TARGET eccdb_binary_import
     AND TARGET eccdb_lef_export AND TARGET eccdb_lef_import)
    add_subdirectory(tests/io/binary)
  endif()
  if(TARGET eccdb_def_import AND TARGET eccdb_def_export)
    add_subdirectory(tests/io/def)
  endif()
  if(TARGET eccdb_lef_import AND TARGET eccdb_def_import)
    add_subdirectory(tests/io/gds)
  endif()
  add_subdirectory(tests/differential)

  get_property(eccdb_subdirs DIRECTORY PROPERTY SUBDIRECTORIES)
  foreach(directory IN LISTS eccdb_subdirs)
    file(RELATIVE_PATH relative_dir "${ECCDB_SOURCE_DIR}" "${directory}")
    if(NOT relative_dir MATCHES "^tests/")
      continue()
    endif()
    get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    if(NOT targets)
      continue()
    endif()
    list(TRANSFORM targets APPEND "_TESTS")
    list(JOIN targets " " eccdb_discovery_lists)
    set(eccdb_extra_labels "")
    if(directory STREQUAL "${ECCDB_SOURCE_DIR}/tests/differential")
      set(eccdb_extra_labels ";eccdb_differential")
    endif()
    get_property(binary_dir DIRECTORY "${directory}" PROPERTY BINARY_DIR)
    configure_file(tests/CTestTiers.cmake.in "${binary_dir}/CTestTiers.cmake" @ONLY)
    set_property(DIRECTORY "${directory}" APPEND PROPERTY TEST_INCLUDE_FILES "${binary_dir}/CTestTiers.cmake")
  endforeach()
endif()

set(_eccdb_database_targets
  eccdb_hierarchy
  eccdb_session
  eccdb_macro_tcl_export
  eccdb_verilog_export
  eccdb_binary_export
  eccdb_binary_import
  eccdb_binary_persistence
  eccdb_binary_v3
  eccdb_def_export
  eccdb_gds_export
  eccdb_design
  eccdb_lef_export
  eccdb_library
  eccdb_service
  eccdb_database_owner
  eccdb_tech_database
)
foreach(_target IN ITEMS
    eccdb_def_import
    eccdb_lef_import)
  if(TARGET ${_target})
    list(APPEND _eccdb_database_targets ${_target})
  endif()
endforeach()
add_custom_target(eccdb_database
  DEPENDS ${_eccdb_database_targets}
)

add_custom_target(eccdb_via_master DEPENDS eccdb_tech_via_master)
add_custom_target(eccdb_via_rule DEPENDS eccdb_tech_via_rule)
add_custom_target(eccdb_via_rule_generate DEPENDS eccdb_tech_via_rule_generate)
add_custom_target(eccdb_tech_layer DEPENDS eccdb_tech_layers)
add_custom_target(eccdb_tech_database_api DEPENDS eccdb_tech_database)
add_custom_target(eccdb_non_default_rule DEPENDS eccdb_tech_non_default_rule)

set(ECCDB_INSTALL_CMAKEDIR
    "${CMAKE_INSTALL_LIBDIR}/cmake/EccDB"
    CACHE STRING "Install directory for the EccDB CMake package")

set(_eccdb_export_targets
  eccdb_core_shared eccdb_core eccdb_entt eccdb_boost_pfr eccdb_sdk ${_eccdb_modules})

# Licenses accompany both the native SDK and the Python runtime wheel.
if(ECCDB_INSTALL_SDK)
  set(_eccdb_license_dir "${CMAKE_INSTALL_DATADIR}/licenses/eccdb")
else()
  set(_eccdb_license_dir "ecc_tools_bin/licenses/eccdb")
endif()
install(FILES
  "${ECCDB_SOURCE_DIR}/LICENSE"
  "${ECCDB_SOURCE_DIR}/NOTICE"
  DESTINATION "${_eccdb_license_dir}"
)
install(FILES "${ECCDB_ECC_TOOLS_ROOT}/src/third_party/entt/LICENSE"
  DESTINATION "${_eccdb_license_dir}/entt"
)
install(FILES
  "${ECCDB_ECC_TOOLS_ROOT}/src/third_party/lefdef/LICENSE"
  "${ECCDB_ECC_TOOLS_ROOT}/src/third_party/lefdef/lef/LICENSE.TXT"
  "${ECCDB_ECC_TOOLS_ROOT}/src/third_party/lefdef/def/LICENSE.TXT"
  DESTINATION "${_eccdb_license_dir}/lefdef"
)

if(NOT ECCDB_INSTALL_SDK)
  install(TARGETS eccdb_core_shared
    LIBRARY DESTINATION "ecc_tools_bin/lib"
    RUNTIME DESTINATION "ecc_tools_bin/lib")
  return()
endif()

install(TARGETS ${_eccdb_export_targets}
  EXPORT EccDBTargets
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)
install(DIRECTORY "${ECCDB_SOURCE_DIR}/include/eccdb/sdk/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/eccdb/sdk"
  FILES_MATCHING PATTERN "*.hpp")
install(DIRECTORY "${ECCDB_SOURCE_DIR}/database/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/eccdb/database"
  FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
)
install(FILES "${ECCDB_SOURCE_DIR}/eccdb.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/eccdb"
)
install(DIRECTORY "${ECCDB_SOURCE_DIR}/storage/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/eccdb/storage"
  FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
)
install(DIRECTORY "${ECCDB_SOURCE_DIR}/service/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/eccdb/service"
  FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
)
install(DIRECTORY "${ECCDB_SOURCE_DIR}/session/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/eccdb/session"
  FILES_MATCHING PATTERN "*.h"
)
foreach(_eccdb_io_header_dir IN ITEMS binary lef def gds tcl verilog)
  install(DIRECTORY "${ECCDB_SOURCE_DIR}/io/${_eccdb_io_header_dir}/"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/eccdb/io/${_eccdb_io_header_dir}"
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
      PATTERN "DefExportWriter.h" EXCLUDE
      PATTERN "DefImportContext.h" EXCLUDE
      PATTERN "GzipDef.h" EXCLUDE
      PATTERN "LefImport.h" EXCLUDE
      PATTERN "LefLibraryImportState.h" EXCLUDE
      PATTERN "LefTechImportState.h" EXCLUDE
      PATTERN "LefTechPropertyParsing.h" EXCLUDE
      PATTERN "TechLefWriter.h" EXCLUDE
      PATTERN "LegacyViewWriter.h" EXCLUDE
  )
endforeach()
unset(_eccdb_io_header_dir)
install(DIRECTORY "${ECCDB_SOURCE_DIR}/index/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/eccdb/index"
  FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
)
install(DIRECTORY "${ECCDB_ECC_TOOLS_ROOT}/src/third_party/entt/entt/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/eccdb/third_party/entt/entt"
  FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
)
configure_package_config_file(
  "${ECCDB_SOURCE_DIR}/cmake/EccDBConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/EccDBConfig.cmake"
  INSTALL_DESTINATION "${ECCDB_INSTALL_CMAKEDIR}"
)
write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/EccDBConfigVersion.cmake"
  VERSION "1.0.0"
  COMPATIBILITY SameMajorVersion
)
install(EXPORT EccDBTargets
  FILE EccDBTargets.cmake
  NAMESPACE EccDB::
  DESTINATION "${ECCDB_INSTALL_CMAKEDIR}"
)
install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/EccDBConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/EccDBConfigVersion.cmake"
  DESTINATION "${ECCDB_INSTALL_CMAKEDIR}"
)

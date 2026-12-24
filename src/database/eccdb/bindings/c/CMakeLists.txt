# SPDX-License-Identifier: MulanPSL-2.0

add_library(eccdb_c SHARED
  src/c_error.cpp src/c_db.cpp src/c_binary.cpp src/c_io.cpp src/c_tx.cpp src/c_tech_lib.cpp
  src/c_design.cpp src/c_geometry.cpp src/c_edit.cpp
  src/c_batch.cpp src/c_arrow.cpp src/c_packs.cpp)
add_library(EccDB::c ALIAS eccdb_c)
set_target_properties(eccdb_c PROPERTIES
  EXPORT_NAME c VERSION 1.0.0 SOVERSION 1
  CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
  INSTALL_RPATH "$ORIGIN")
target_compile_definitions(eccdb_c PRIVATE ECCDB_C_BUILD)
target_link_libraries(eccdb_c PRIVATE eccdb_core_shared)
target_include_directories(eccdb_c PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include/eccdb_c>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb_c>)
if(UNIX AND NOT APPLE)
  set(_version_script "${CMAKE_CURRENT_SOURCE_DIR}/eccdb_c.map")
  target_link_options(eccdb_c PRIVATE "LINKER:--version-script,${_version_script}" "LINKER:-z,defs")
  set_property(TARGET eccdb_c APPEND PROPERTY LINK_DEPENDS "${_version_script}")
endif()
if(ECCDB_INSTALL_SDK)
  file(RELATIVE_PATH ECCDB_PC_PREFIX "/${CMAKE_INSTALL_LIBDIR}/pkgconfig" "/")
  string(REGEX REPLACE "/$" "" ECCDB_PC_PREFIX "${ECCDB_PC_PREFIX}")
  configure_file(eccdb_c.pc.in eccdb_c.pc @ONLY)
  install(TARGETS eccdb_c EXPORT EccDBTargets
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  install(DIRECTORY include/eccdb_c DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/eccdb_c.pc"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
endif()

if(ECCDB_BUILD_TESTS)
  if(TARGET eccdb_lef_import AND TARGET eccdb_def_import AND TARGET eccdb_verilog_import)
    add_executable(c11_consumer_test tests/c11_consumer_test.c)
    set_target_properties(c11_consumer_test PROPERTIES
      C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
    target_compile_options(c11_consumer_test PRIVATE -Wall -Wextra -Werror -pedantic)
    target_link_libraries(c11_consumer_test PRIVATE EccDB::c)
    add_test(NAME c11_consumer_test COMMAND c11_consumer_test)
  endif()
  if(UNIX AND NOT APPLE)
    add_test(NAME symbols_check COMMAND "${CMAKE_COMMAND}"
      "-DNM=${CMAKE_NM}" "-DLIBRARY=$<TARGET_FILE:eccdb_c>"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/symbols_check.cmake")
  endif()
  if(ECCDB_INSTALL_SDK)
    find_program(ECCDB_PKG_CONFIG pkg-config REQUIRED)
    add_executable(abi_isolation_test tests/abi_isolation_test.cpp)
    target_compile_features(abi_isolation_test PRIVATE cxx_std_20)
    string(TOUPPER "${CMAKE_BUILD_TYPE}" _build_type)
    set(_c_flags "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_${_build_type}} ${CMAKE_EXE_LINKER_FLAGS}")
    add_test(NAME abi_isolation_test COMMAND abi_isolation_test "${CMAKE_COMMAND}" "${CMAKE_BINARY_DIR}"
      "${CMAKE_C_COMPILER}" "${ECCDB_PKG_CONFIG}" "${CMAKE_INSTALL_LIBDIR}" "${CMAKE_INSTALL_INCLUDEDIR}"
      "${_c_flags}")
  endif()
  get_property(consumer_tests DIRECTORY PROPERTY TESTS)
  if(consumer_tests)
    set_tests_properties(${consumer_tests} PROPERTIES LABELS eccdb_core)
  endif()
endif()

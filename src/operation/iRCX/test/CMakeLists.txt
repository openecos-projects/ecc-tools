if(NOT BUILD_TESTING)
  return()
endif()

add_custom_target(ircx_tests)

function(ircx_test_target target)
  cmake_parse_arguments(TEST "" "" "SOURCES;LIBRARIES" ${ARGN})
  add_executable(${target} ${TEST_SOURCES})
  target_link_libraries(${target} PRIVATE ${TEST_LIBRARIES})
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(${target} PRIVATE cxx_std_20)
  # Assertions are part of the test contract in every build configuration.
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /UNDEBUG)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
  endif()
  set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
  add_dependencies(ircx_tests ${target})
endfunction()

function(ircx_test_case name target labels)
  add_test(NAME ${name} COMMAND ${target} ${ARGN})
  set(work_dir "${CMAKE_CURRENT_BINARY_DIR}/work/${name}")
  file(MAKE_DIRECTORY "${work_dir}")
  set_tests_properties(${name} PROPERTIES LABELS "ircx;${labels}" TIMEOUT 120 WORKING_DIRECTORY "${work_dir}")
endfunction()

# The reader suite also runs with just the standalone ITF library.
find_package(Threads REQUIRED)
ircx_test_target(ircx_process_parser_test SOURCES RCXProcessParserTest.cpp
  LIBRARIES ircx_itf_parser Threads::Threads)
ircx_test_case(ircx_process_parser_test ircx_process_parser_test "process;unit")
if(NOT TARGET ircx_process_evaluator)
  return()
endif()

ircx_test_target(ircx_process_evaluator_test SOURCES RCXProcessEvaluatorTest.cpp
  LIBRARIES ircx_itf_parser ircx_process_evaluator)
ircx_test_target(ircx_spatial_process_test SOURCES RCXSpatialProcessTest.cpp
  LIBRARIES ircx_process_evaluator)
foreach(suite process_evaluator spatial_process)
  ircx_test_case(ircx_${suite}_test ircx_${suite}_test "process;unit")
endforeach()

find_package(Python3 3.9 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  ircx_test_case(ircx_native_fixture_test "${Python3_EXECUTABLE}" python
    -B -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}" -p test_native_fixture.py -v)
endif()

if(NOT TARGET ircx_interface)
  return()
endif()

# Unit tests that use the extractor's data types and utilities.
ircx_test_target(ircx_data_manager_test SOURCES RCXDataManagerTest.cpp LIBRARIES ircx_data_manager)
ircx_test_target(ircx_utility_test SOURCES RCXUtilityTest.cpp LIBRARIES ircx_utility)
ircx_test_target(ircx_metal_density_test SOURCES RCXMetalDensityTest.cpp LIBRARIES ircx_metal_density)
foreach(suite data_manager utility metal_density)
  ircx_test_case(ircx_${suite}_test ircx_${suite}_test unit)
endforeach()

# Integration tests use small, synthetic in-memory designs.
ircx_test_target(ircx_layout_density_test SOURCES RCXLayoutDensityTest.cpp
  LIBRARIES ircx_var_processor ircx_itf_parser)
ircx_test_case(ircx_layout_density_test ircx_layout_density_test integration)

ircx_test_target(ircx_spef_test SOURCES RCXSPEFTest.cpp LIBRARIES ircx_spef_writer ircx_aux spef)
foreach(scenario summary decode names comments empty_sections plot_names topology_names)
  ircx_test_case(ircx_spef_${scenario} ircx_spef_test integration ${scenario})
endforeach()

ircx_test_target(ircx_open_captab_test
  SOURCES RCXOpenCapTabTest.cpp)
target_include_directories(ircx_open_captab_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../source/cap_table")
ircx_test_case(ircx_open_captab_test ircx_open_captab_test unit)

ircx_test_target(ircx_signoff_cap_library_test
  SOURCES RCXSignoffCapLibraryTest.cpp
  LIBRARIES ircx_signoff_cap_table)
ircx_test_case(ircx_signoff_cap_library_test ircx_signoff_cap_library_test unit)

ircx_test_target(ircx_signoff_cap_accuracy_test
  SOURCES RCXSignoffCapAccuracyTest.cpp
  LIBRARIES ircx_interface ircx_signoff_cap_table ircx_itf_parser ircx_field_stack ircx_sfs_fdm2d)
ircx_test_case(ircx_signoff_cap_accuracy_test ircx_signoff_cap_accuracy_test integration)

ircx_test_target(ircx_captab_gen_test
  SOURCES RCXCaptabGenTest.cpp
  LIBRARIES ircx_interface ircx_data_manager ircx_itf_parser ircx_cap_table ircx_utility)
ircx_test_case(ircx_captab_gen_test ircx_captab_gen_test integration)

ircx_test_target(ircx_field_solver_test
  SOURCES RCXFieldSolverTest.cpp
  LIBRARIES ircx_interface ircx_data_manager ircx_itf_parser ircx_cap_table ircx_utility)
ircx_test_case(ircx_field_solver_test ircx_field_solver_test integration)

ircx_test_target(ircx_signoff_cap_engine_test
  SOURCES RCXSignoffCapEngineTest.cpp
  LIBRARIES ircx_cap_extractor ircx_interface ircx_aux ircx_module ircx_data_manager ircx_utility spef)
foreach(scenario exact_cross_coverage process_edge_unclamped end_to_end cross_layer_debit topology_and_shielding
    legacy_text legacy_text_scaled mixed_corners legacy_missing_layer reject_spef_file reject_text)
  ircx_test_case(ircx_signoff_cap_engine_${scenario} ircx_signoff_cap_engine_test unit ${scenario})
endforeach()

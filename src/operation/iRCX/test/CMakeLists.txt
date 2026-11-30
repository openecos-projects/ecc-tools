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

# These suites are available in both the standalone process and full builds.
find_package(Threads REQUIRED)
ircx_test_target(ircx_process_parser_test SOURCES RCXProcessParserTest.cpp
  LIBRARIES ircx_process_parser Threads::Threads)
ircx_test_target(ircx_process_evaluator_test SOURCES RCXProcessEvaluatorTest.cpp
  LIBRARIES ircx_process_parser ircx_process_evaluator)
ircx_test_target(ircx_spatial_process_test SOURCES RCXSpatialProcessTest.cpp
  LIBRARIES ircx_process_evaluator)
foreach(suite process_parser process_evaluator spatial_process)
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

  add_executable(ircx_spef_test RCXSPEFTest.cpp)
  target_link_libraries(ircx_spef_test PRIVATE ircx_spef_writer ircx_aux spef)
  foreach(scenario decode names comments empty_sections plot_names topology_names)
    add_test(NAME ircx_spef_${scenario} COMMAND ircx_spef_test ${scenario})
  endforeach()
endif()

if(BUILD_TESTING)
  add_executable(ircx_grid_layer_names_test RCXGridLayerNamesTest.cpp)
  target_link_libraries(ircx_grid_layer_names_test PRIVATE ircx_cap_extractor)
  add_test(NAME ircx_grid_layer_names_test COMMAND ircx_grid_layer_names_test)
  add_executable(ircx_pattern_test RCXPatternTest.cpp)
  target_link_libraries(ircx_pattern_test PRIVATE ircx_cap_extractor)
  target_compile_options(ircx_pattern_test PRIVATE -UNDEBUG)
  add_test(NAME ircx_pattern_test COMMAND ircx_pattern_test)
  foreach(model side_tangent polynomial)
    add_test(NAME ircx_nominal_table_${model} COMMAND ircx_grid_layer_names_test ${model})
  endforeach()
endif()

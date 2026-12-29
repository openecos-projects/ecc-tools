if(BUILD_TESTING)
  add_executable(ircx_metal_density_test RCXMetalDensityTest.cpp)
  target_link_libraries(ircx_metal_density_test PRIVATE ircx_metal_density)
  add_test(NAME ircx_metal_density_test COMMAND ircx_metal_density_test)
  add_executable(ircx_layout_density_test RCXLayoutDensityTest.cpp)
  target_link_libraries(ircx_layout_density_test PRIVATE ircx_var_processor ircx_process_parser)
  add_test(NAME ircx_layout_density_test COMMAND ircx_layout_density_test)

  add_executable(ircx_data_manager_test
      RCXDataManagerTest.cpp
  )

  target_link_libraries(ircx_data_manager_test
      PRIVATE
      ircx_data_manager
  )

  add_test(NAME ircx_data_manager_test COMMAND ircx_data_manager_test)

  add_executable(ircx_utility_test
      RCXUtilityTest.cpp
  )

  target_link_libraries(ircx_utility_test
      PRIVATE
      ircx_utility
  )

  add_test(NAME ircx_utility_test COMMAND ircx_utility_test)

  add_executable(ircx_spef_test RCXSPEFTest.cpp)
  target_link_libraries(ircx_spef_test PRIVATE ircx_spef_writer ircx_aux spef)
  foreach(scenario summary decode names comments empty_sections plot_names topology_names)
    add_test(NAME ircx_spef_${scenario} COMMAND ircx_spef_test ${scenario})
  endforeach()
endif()

if(BUILD_TESTING)
  add_executable(ircx_field_solver_test RCXFieldSolverTest.cpp)
  target_link_libraries(ircx_field_solver_test PRIVATE ircx_interface ircx_data_manager ircx_process_parser ircx_cap_table ircx_utility)
  target_compile_options(ircx_field_solver_test PRIVATE -UNDEBUG)
  add_test(NAME ircx_field_solver_test COMMAND ircx_field_solver_test)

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

  add_executable(ircx_pattern_cap_engine_test RCXPatternCapEngineTest.cpp)
  target_link_libraries(ircx_pattern_cap_engine_test PRIVATE
      ircx_cap_extractor ircx_interface ircx_aux ircx_module ircx_data_manager ircx_utility spef)
  target_compile_options(ircx_pattern_cap_engine_test PRIVATE -UNDEBUG)
  foreach(scenario exact_cross_coverage pattern_table_green_etch process_edge_unclamped
      retention_exact_layer config_pattern_library_dir unified_v2_bundle direct_25d_engine
      grid_lookup_matches_engine binary_io_roundtrip v1_fallback_compatibility empty_mapping_file)
    add_test(NAME ircx_pattern_cap_engine_${scenario} COMMAND ircx_pattern_cap_engine_test ${scenario})
    set_tests_properties(ircx_pattern_cap_engine_${scenario} PROPERTIES LABELS "ircx;unit")
  endforeach()
endif()

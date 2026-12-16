add_library(icts_source_data_manager_adapter_sdc_generated_clock STATIC SDCGeneratedClockResolver.cc)

target_include_directories(
  icts_source_data_manager_adapter_sdc_generated_clock
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
  icts_source_data_manager_adapter_sdc_generated_clock
  PRIVATE
  icts_source_data_manager_constraints
)

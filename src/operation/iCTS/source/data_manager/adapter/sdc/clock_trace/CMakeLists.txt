add_library(
  icts_source_data_manager_adapter_sdc_clock_trace
  STATIC
  ClockTraceOwnership.cc
  ClockTracePins.cc
  ClockTraceResolve.cc
  ClockTraceSinkSearch.cc
  ClockTraceResolver.cc
)

target_include_directories(
  icts_source_data_manager_adapter_sdc_clock_trace
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
  icts_source_data_manager_adapter_sdc_clock_trace
  PUBLIC
  icts_source_data_manager_constraints
  PRIVATE
  icts_source_data_manager_adapter_fast_sta_liberty_model
  icts_source_toolkit_logger
  idb
  liberty
  OpenMP::OpenMP_CXX
)

add_library(icts_source_data_manager_adapter_fast_sta_clock_tree STATIC FastSTAClockTree.cc)

target_include_directories(
  icts_source_data_manager_adapter_fast_sta_clock_tree
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
  icts_source_data_manager_adapter_fast_sta_clock_tree
  PUBLIC
  icts_source_data_manager_adapter_fast_sta_state
  PRIVATE
  icts_source_data_manager_adapter_fast_sta_parasitics
  icts_source_data_manager_design
  icts_source_toolkit_logger
)

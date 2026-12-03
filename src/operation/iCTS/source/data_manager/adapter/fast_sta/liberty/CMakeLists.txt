add_library(icts_source_data_manager_adapter_fast_sta_liberty STATIC FastSTALiberty.cc)

target_include_directories(
  icts_source_data_manager_adapter_fast_sta_liberty
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  PRIVATE
  ${HOME_DATABASE}/manager/parser
)

target_link_libraries(
  icts_source_data_manager_adapter_fast_sta_liberty
  PUBLIC
  icts_source_data_manager_adapter_fast_sta_liberty_model
  PRIVATE
  icts_source_data_manager_adapter_fast_sta_state
  icts_source_data_manager_io
  liberty
)

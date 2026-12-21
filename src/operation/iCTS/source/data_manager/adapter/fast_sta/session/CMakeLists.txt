add_library(
  icts_source_data_manager_adapter_fast_sta_session
  STATIC
  FastSTAContextQueries.cc
  FastSTAContextStore.cc
)

target_include_directories(icts_source_data_manager_adapter_fast_sta_session PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(
  icts_source_data_manager_adapter_fast_sta_session
  PUBLIC
  icts_source_data_manager_adapter_fast_sta_state
  icts_source_data_manager_adapter_fast_sta_timing
  PRIVATE
  icts_source_data_manager_adapter_fast_sta_liberty
)

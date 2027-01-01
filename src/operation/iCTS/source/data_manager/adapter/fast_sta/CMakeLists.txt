if(DEBUG_ICTS_SOURCE_DATA_MANAGER_ADAPTER_FAST_STA)
  if(MSVC)
    add_compile_options(/Zi /Od /Ob0)
    add_link_options(/DEBUG)
  else()
    add_compile_options(-g3 -O0 -fno-inline -fno-omit-frame-pointer)
  endif()
endif()

add_subdirectory(liberty_model)
add_subdirectory(state)
add_subdirectory(liberty)
add_subdirectory(parasitics)
add_subdirectory(clock_tree)
add_subdirectory(timing)
add_subdirectory(power)
add_subdirectory(builder)
add_subdirectory(session)

add_library(icts_source_data_manager_adapter_fast_sta STATIC FastSTA.cc FastSTAHoldCoiFacade.cc FastSTAScopedView.cc)

target_include_directories(icts_source_data_manager_adapter_fast_sta PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(
  icts_source_data_manager_adapter_fast_sta
  PUBLIC
  icts_source_data_manager_adapter_fast_sta_state
  PRIVATE
  icts_source_data_manager_adapter_fast_sta_session
  icts_source_data_manager_adapter_fast_sta_builder
  icts_source_data_manager_adapter_fast_sta_power
  icts_source_data_manager_adapter_fast_sta_timing
  icts_source_data_manager_adapter_fast_sta_parasitics
  icts_source_data_manager_design
  icts_source_data_manager_io
  icts_source_toolkit_logger
  icts_source_toolkit_utility
)

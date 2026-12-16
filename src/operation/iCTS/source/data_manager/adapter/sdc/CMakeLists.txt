if(DEBUG_ICTS_SOURCE_DATA_MANAGER_ADAPTER_SDC)
  if(MSVC)
    add_compile_options(/Zi /Od /Ob0)
    add_link_options(/DEBUG)
  else()
    add_compile_options(-g3 -O0 -fno-inline -fno-omit-frame-pointer)
  endif()
endif()

add_subdirectory(reader)
add_subdirectory(generated_clock)
add_subdirectory(clock_trace)

add_library(icts_source_data_manager_adapter_sdc INTERFACE)

target_include_directories(
  icts_source_data_manager_adapter_sdc
  INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${ICTS_DATA_MANAGER_ADAPTER}
)

target_link_libraries(
  icts_source_data_manager_adapter_sdc
  INTERFACE
  icts_source_data_manager_adapter_sdc_reader
  icts_source_data_manager_adapter_sdc_generated_clock
  icts_source_data_manager_adapter_sdc_clock_trace
)

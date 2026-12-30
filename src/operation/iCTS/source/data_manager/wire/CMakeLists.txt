add_library(icts_source_data_manager_wire ClockWireTechnology.cc RcModelProvider.cc RcModelProvider.hh)

target_link_libraries(icts_source_data_manager_wire PUBLIC icts_source_toolkit_geometry PRIVATE ircx_cap_table ircx_itf_parser ircx_process_evaluator)

target_include_directories(icts_source_data_manager_wire PUBLIC ${ICTS_DATA_MANAGER_WIRE} ${ICTS_DATA_MANAGER})

if(DEBUG_ICTS_SOURCE_DATA_MANAGER_WIRE)
  if(MSVC)
    target_compile_options(icts_source_data_manager_wire PUBLIC /Zi /Od /Ob0)
  else()
    target_compile_options(icts_source_data_manager_wire PUBLIC -g3 -O0 -fno-inline -fno-omit-frame-pointer)
  endif()
endif()

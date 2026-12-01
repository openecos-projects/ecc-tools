add_library(
  icts_source_module_synthesis_source_normalization
  ${ICTS_MODULE_SYNTHESIS_SOURCE_NORMALIZATION}/ClockSourceNormalization.cc
)

target_link_libraries(
  icts_source_module_synthesis_source_normalization
  PRIVATE
  icts_source_data_manager_config
  icts_source_data_manager_design
  icts_source_data_manager_io
  icts_source_data_manager_adapter_fast_sta_liberty
  icts_source_module_routing_local_legalization
  icts_source_module_synthesis_unified_cluster
  icts_source_toolkit_logger
)

target_include_directories(
  icts_source_module_synthesis_source_normalization
  PUBLIC
  ${ICTS_MODULE}
)

if(DEBUG_ICTS_SOURCE_MODULE_SYNTHESIS_SOURCE_NORMALIZATION)
  if(MSVC)
    target_compile_options(icts_source_module_synthesis_source_normalization PRIVATE /Zi /Od /Ob0)
    target_link_options(icts_source_module_synthesis_source_normalization PRIVATE /DEBUG)
  else()
    target_compile_options(icts_source_module_synthesis_source_normalization PRIVATE -g3 -O0 -fno-inline -fno-omit-frame-pointer)
  endif()
endif()

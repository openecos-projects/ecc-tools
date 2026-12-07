add_library(
  icts_source_module_synthesis_realization
  STATIC
  BufferInsertion.cc
  ClockLayoutProjection.cc
  ClockNetlistOps.cc
  ClockTopology.cc
  SynthesisStatus.cc
)

target_link_libraries(
  icts_source_module_synthesis_realization
  PUBLIC
  icts_source_module_synthesis_model
  PRIVATE
  icts_source_data_manager_io
  icts_source_data_manager_summary
  icts_source_module_routing
  icts_source_toolkit_logger
)

target_include_directories(icts_source_module_synthesis_realization PUBLIC ${ICTS_MODULE})

if(DEBUG_ICTS_SOURCE_MODULE_SYNTHESIS_REALIZATION)
  if(MSVC)
    target_compile_options(icts_source_module_synthesis_realization PRIVATE /Zi /Od /Ob0)
    target_link_options(icts_source_module_synthesis_realization PRIVATE /DEBUG)
  else()
    target_compile_options(icts_source_module_synthesis_realization PRIVATE -g3 -O0 -fno-inline -fno-omit-frame-pointer)
  endif()
endif()

add_library(
  icts_source_module_synthesis_conditioning
  STATIC
  BoundaryRegionSynthesis.cc
  ClockConditioner.cc
  ClockGateResize.cc
  ClockGateResizeHold.cc
  ClockGateResizeRestore.cc
  ClockGateLeakageRecovery.cc
  ClockGateLeakageRecovery.hh
  SinkClassifier.cc
)

target_link_libraries(
  icts_source_module_synthesis_conditioning
  PUBLIC
  icts_source_data_manager_adapter_fast_sta
  icts_source_data_manager_design
  icts_source_module_synthesis_model
  PRIVATE
  icts_source_data_manager_adapter_fast_sta_liberty
  icts_source_data_manager_config
  icts_source_data_manager_io
  icts_source_data_manager_policy
  icts_source_module_routing_legalization
  icts_source_module_synthesis_clustering
  icts_source_module_synthesis_realization
  icts_source_toolkit_logger
  icts_source_toolkit_monitor
  icts_source_toolkit_utility
)

target_include_directories(icts_source_module_synthesis_conditioning PUBLIC ${ICTS_MODULE})

if(DEBUG_ICTS_SOURCE_MODULE_SYNTHESIS_CONDITIONING)
  if(MSVC)
    target_compile_options(icts_source_module_synthesis_conditioning PRIVATE /Zi /Od /Ob0)
    target_link_options(icts_source_module_synthesis_conditioning PRIVATE /DEBUG)
  else()
    target_compile_options(icts_source_module_synthesis_conditioning PRIVATE -g3 -O0 -fno-inline -fno-omit-frame-pointer)
  endif()
endif()

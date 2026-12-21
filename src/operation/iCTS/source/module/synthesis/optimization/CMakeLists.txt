add_library(
  icts_source_module_synthesis_optimization
  STATIC
  AreaRecovery.cc
  ClockEditDelta.cc
  ClockEvalState.cc
  ClockOptimizer.cc
  ClockTreeEditor.cc
  ClockTreeTiming.cc
  ClockTreeUpdater.cc
  DelayOpt.cc
  SkewBalancer.cc
  TreeRefine.cc
)

target_link_libraries(
  icts_source_module_synthesis_optimization
  PUBLIC
  icts_source_data_manager
  icts_source_data_manager_adapter_fast_sta_liberty
  icts_source_module_routing_legalization
  icts_source_module_synthesis_model
  PRIVATE
  icts_source_module_routing_flute
  icts_source_module_synthesis_conditioning
  icts_source_module_synthesis_realization
  icts_source_toolkit_logger
  icts_source_toolkit_monitor
  icts_source_toolkit_utility
)

target_include_directories(icts_source_module_synthesis_optimization PUBLIC ${ICTS_MODULE})

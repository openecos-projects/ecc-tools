add_library(
  icts_source_module_synthesis_model
  STATIC
  ClockBuildResult.hh
  ClockLoad.hh
  MacroCrossings.cc
  MacroCrossings.hh
  RouteEstimator.cc
  RouteEstimatorVia.cc
  RouteEstimator.hh
  StageTimingModel.cc
  StageTimingModel.hh
)

target_link_libraries(
  icts_source_module_synthesis_model
  PUBLIC
  icts_source_data_manager_adapter_fast_sta_state
  icts_source_module_routing_route_geometry
  PRIVATE
  icts_source_data_manager_adapter_fast_sta_parasitics
  icts_source_data_manager_adapter_fast_sta_timing
  icts_source_module_routing_flute
)

target_include_directories(icts_source_module_synthesis_model PUBLIC ${ICTS_MODULE})

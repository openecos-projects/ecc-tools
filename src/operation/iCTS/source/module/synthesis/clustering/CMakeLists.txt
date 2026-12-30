add_library(
  icts_source_module_synthesis_clustering
  STATIC
  ClockTreeBuilder.cc
  ClockLoadTrigger.cc
  ClusterInputPrep.cc
  ClusterLevel.cc
  ClusterSynthesizer.cc
  ClusterSynthesizerHelpers.cc
  CostDrivenKMeans.cc
  DriverPlacement.cc
  RadialTopology.cc
  RootClosure.cc
  RootClosureEscape.cc
  RootClosureEscape.hh
  RootClosureBoundaryAlign.cc
  TreeMaterializer.cc
)

target_link_libraries(
  icts_source_module_synthesis_clustering
  PUBLIC
  icts_source_data_manager_adapter_fast_sta
  icts_source_data_manager_adapter_fast_sta_liberty
  icts_source_module_routing_legalization
  icts_source_module_synthesis_model
  PRIVATE
  icts_source_data_manager_config
  icts_source_data_manager_io
  icts_source_module_synthesis_realization
  icts_source_toolkit_logger
  icts_source_toolkit_monitor
)

target_include_directories(icts_source_module_synthesis_clustering PUBLIC ${ICTS_MODULE} ${PROJECT_SOURCE_DIR}/src
                           ${PROJECT_SOURCE_DIR}/src/interface/tcl/tcl_engine)

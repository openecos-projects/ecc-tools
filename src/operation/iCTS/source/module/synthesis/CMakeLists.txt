set(ICTS_MODULE_SYNTHESIS_DISTRIBUTION ${ICTS_MODULE_SYNTHESIS}/distribution)
set(ICTS_MODULE_SYNTHESIS_REALIZATION ${ICTS_MODULE_SYNTHESIS}/realization)
set(ICTS_MODULE_SYNTHESIS_SOURCE_NORMALIZATION ${ICTS_MODULE_SYNTHESIS}/source_normalization)
set(ICTS_MODULE_SYNTHESIS_TOPOLOGY ${ICTS_MODULE_SYNTHESIS}/topology)
set(ICTS_MODULE_SYNTHESIS_TRACE ${ICTS_MODULE_SYNTHESIS}/trace)

add_subdirectory(${ICTS_MODULE_SYNTHESIS_REALIZATION})
add_subdirectory(${ICTS_MODULE_SYNTHESIS_SOURCE_NORMALIZATION})
add_subdirectory(${ICTS_MODULE_SYNTHESIS_TRACE})
add_subdirectory(${ICTS_MODULE_SYNTHESIS_DISTRIBUTION})
add_subdirectory(${ICTS_MODULE_SYNTHESIS_TOPOLOGY})
add_subdirectory(unified_cluster)
add_subdirectory(unified_opt)

add_library(
  icts_source_module_synthesis
  ${ICTS_MODULE_SYNTHESIS}/Synthesis.cc
  unified_cluster/UnifiedClusterBridge.cc
  unified_opt/UnifiedOptimization.cc
)

target_link_libraries(
  icts_source_module_synthesis
  PUBLIC
  icts_source_data_manager
  icts_source_module_synthesis_trace_domain_status
  PRIVATE
  icts_source_module_synthesis_source_normalization
  icts_source_module_synthesis_distribution
  icts_source_module_routing
  icts_source_module_routing_local_legalization
  icts_source_data_manager_adapter_fast_sta_liberty
  icts_source_module_synthesis_topology
  icts_source_module_synthesis_unified_cluster
  icts_source_module_synthesis_unified_opt
  icts_source_toolkit_logger
  icts_source_toolkit_monitor
)

target_include_directories(
  icts_source_module_synthesis
  PUBLIC
  ${ICTS_MODULE}
)

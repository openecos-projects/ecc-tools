set(ICTS_MODULE_SYNTHESIS_TOPOLOGY_BUFFER ${ICTS_MODULE_SYNTHESIS_TOPOLOGY}/buffer)

add_subdirectory(${ICTS_MODULE_SYNTHESIS_TOPOLOGY_BUFFER})

add_library(
  icts_source_module_synthesis_topology
  ${ICTS_MODULE_SYNTHESIS_TOPOLOGY}/Topology.cc
  ${ICTS_MODULE_SYNTHESIS_TOPOLOGY}/layout/ClockLayoutBuilder.cc
)

target_link_libraries(
  icts_source_module_synthesis_topology
  PUBLIC
  icts_source_data_manager_design
  PRIVATE
  icts_source_module_synthesis_topology_buffer
  icts_source_data_manager_config
  icts_source_data_manager_io
  icts_source_data_manager_spatial
  icts_source_module_routing
  icts_source_module_synthesis_realization
  icts_source_module_synthesis_trace_domain_status
  icts_source_toolkit_geometry
  icts_source_toolkit_logger
)

target_include_directories(
  icts_source_module_synthesis_topology
  PUBLIC
  ${ICTS_SOURCE}
  ${ICTS_MODULE}
)

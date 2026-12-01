add_library(icts_source_module_synthesis_topology_buffer ${ICTS_MODULE_SYNTHESIS_TOPOLOGY_BUFFER}/BufferInsertion.cc)

target_link_libraries(
  icts_source_module_synthesis_topology_buffer
  PUBLIC
  icts_source_data_manager_design
  PRIVATE
  icts_source_data_manager_spatial
  icts_source_toolkit_logger
)

target_include_directories(
  icts_source_module_synthesis_topology_buffer
  PUBLIC
  ${ICTS_MODULE}
)

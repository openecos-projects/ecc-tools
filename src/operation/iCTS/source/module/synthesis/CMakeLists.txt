add_subdirectory(model)
add_subdirectory(conditioning)
add_subdirectory(realization)
add_subdirectory(clustering)
add_subdirectory(optimization)

add_library(icts_source_module_synthesis STATIC Synthesis.cc)

target_link_libraries(
  icts_source_module_synthesis
  PUBLIC
  icts_source_data_manager
  PRIVATE
  icts_source_data_manager_adapter_fast_sta
  icts_source_module_routing
  icts_source_module_synthesis_clustering
  icts_source_module_synthesis_conditioning
  icts_source_module_synthesis_optimization
  icts_source_module_synthesis_realization
  icts_source_toolkit_logger
  icts_source_toolkit_monitor
)

target_include_directories(
  icts_source_module_synthesis
  PUBLIC
  ${ICTS_MODULE}
)

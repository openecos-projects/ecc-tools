add_library(
  icts_source_module_output_visualization_gds
  STATIC
  GDSStream.cc
  GDSVisualization.cc
  LayerPolicy.cc
)

target_link_libraries(
  icts_source_module_output_visualization_gds
  PRIVATE
  icts_source_data_manager_config
  icts_source_module_output_visualization_drawing
  icts_source_toolkit_geometry
  icts_source_toolkit_logger
)

target_include_directories(
  icts_source_module_output_visualization_gds
  PUBLIC
  ${ICTS_MODULE}
)

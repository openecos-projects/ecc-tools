add_library(
  icts_source_module_evaluation_metrics
  ${ICTS_MODULE_EVALUATION_METRICS}/QOREvaluation.cc
  ${ICTS_MODULE_EVALUATION_METRICS}/QOREvaluationMetrics.cc
)

target_link_libraries(
  icts_source_module_evaluation_metrics
  PUBLIC
  icts_source_data_manager_design
  icts_source_data_manager_summary
  PRIVATE
  icts_source_data_manager_config
  icts_source_data_manager_io
  icts_source_module_routing
  icts_source_toolkit_logger
)

target_include_directories(
  icts_source_module_evaluation_metrics
  PUBLIC
  ${ICTS_MODULE}
)

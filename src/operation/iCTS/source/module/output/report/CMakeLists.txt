add_library(
  icts_source_module_output_report
  ${ICTS_MODULE_OUTPUT_REPORT}/QORReport.cc
)

target_link_libraries(
  icts_source_module_output_report
  PRIVATE
  icts_source_data_manager_summary
  icts_source_module_evaluation_metrics
  icts_source_toolkit_logger
)

target_include_directories(
  icts_source_module_output_report
  PUBLIC
  ${ICTS_MODULE}
)

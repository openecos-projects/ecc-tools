add_library(icts_source_data_manager_summary INTERFACE)

target_include_directories(
  icts_source_data_manager_summary
  INTERFACE
  ${ICTS_DATA_MANAGER_SUMMARY}
  ${ICTS_DATA_MANAGER}
)

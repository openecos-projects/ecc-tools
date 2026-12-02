add_library(
  icts_source_data_manager_adapter_fast_sta_liberty_model
  STATIC
  FastSTACondition.cc
  FastSTALibertyModel.cc
)

target_include_directories(
  icts_source_data_manager_adapter_fast_sta_liberty_model
  PUBLIC
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA}
)

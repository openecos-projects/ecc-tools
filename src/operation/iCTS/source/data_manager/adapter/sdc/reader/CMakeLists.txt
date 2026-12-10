add_library(icts_source_data_manager_adapter_sdc_reader STATIC IstaConstraintReader.cc)

target_include_directories(
  icts_source_data_manager_adapter_sdc_reader
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  PRIVATE
  ${HOME_OPERATION}/iSTA/source
)

target_link_libraries(
  icts_source_data_manager_adapter_sdc_reader
  PUBLIC
  icts_source_data_manager_constraints
  PRIVATE
  idm
  icts_source_toolkit_logger
  icts_source_toolkit_monitor
  ista_interface
  ista_data_manager
)

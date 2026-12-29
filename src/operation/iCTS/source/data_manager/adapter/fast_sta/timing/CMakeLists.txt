add_library(
  icts_source_data_manager_adapter_fast_sta_timing
  STATIC
  FastSTAClockGateResize.cc
  FastSTAClockGateResizeMeasurements.cc
  FastSTAClockPropagation.cc
  FastSTAConstraints.cc
  FastSTADmpCeff.cc
  FastSTADmpCeffEquations.cc
  FastSTADmpCeffShared.cc
  FastSTADmpCeffSolver.cc
  FastSTADriverResponseMemo.cc
  FastSTAElectrical.cc
  FastSTAEvents.cc
  FastSTALogicAnalysis.cc
  FastSTALaunchDag.cc
  FastSTAGateBatchCheck.cc
  FastSTALogicPublication.cc
  FastSTALogicPropagation.cc
  FastSTATiming.cc
)

target_include_directories(icts_source_data_manager_adapter_fast_sta_timing PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(
  icts_source_data_manager_adapter_fast_sta_timing
  PUBLIC
  icts_source_data_manager_adapter_fast_sta_liberty_model
  icts_source_data_manager_adapter_fast_sta_state
  PRIVATE
  icts_source_data_manager_adapter_fast_sta_parasitics
  icts_source_data_manager_adapter_fast_sta_liberty
  icts_source_data_manager_adapter_sdc
  icts_source_data_manager_io
  icts_source_data_manager_wire
  icts_source_toolkit_logger
)

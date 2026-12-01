add_library(
  icts_source_data_manager_adapter_sdc
  ${ICTS_DATA_MANAGER_ADAPTER_SDC}/reader/IstaConstraintReader.cc
  ${ICTS_DATA_MANAGER_ADAPTER_SDC}/generated_clock/SDCGeneratedClockResolver.cc
  ${ICTS_DATA_MANAGER_ADAPTER_SDC}/clock_trace/ClockTraceResolver.cc
  ${ICTS_DATA_MANAGER_ADAPTER_SDC}/clock_trace/ClockTracePins.cc
  ${ICTS_DATA_MANAGER_ADAPTER_SDC}/clock_trace/ClockTraceOwnership.cc
  ${ICTS_DATA_MANAGER_ADAPTER_SDC}/clock_trace/ClockTraceResolve.cc
)

target_include_directories(
  icts_source_data_manager_adapter_sdc
  PUBLIC
  # First, so a plain "Config.hh" in this component means the CTS session
  # configuration, not the Liberty parser's own Config.hh.
  ${ICTS_DATA_MANAGER}/config
  ${ICTS_DATA_MANAGER_ADAPTER_SDC}
  ${ICTS_DATA_MANAGER_ADAPTER_SDC}/clock_trace
  ${ICTS_DATA_MANAGER_ADAPTER_SDC}/reader
  ${ICTS_DATA_MANAGER_ADAPTER_SDC}/generated_clock
  ${ICTS_DATA_MANAGER_ADAPTER}
  ${ICTS_DATA_MANAGER}
  PRIVATE
  ${ICTS_DATA_MANAGER_ADAPTER}/fast_sta/liberty
  ${ICTS_TOOLKIT}
  ${HOME_DATABASE}/data/design
  ${HOME_DATABASE}/data/design/db_design
  ${HOME_DATABASE}/data/design/db_layout
  ${HOME_DATABASE}/manager/builder
  ${HOME_OPERATION}/iSTA/source
  ${HOME_OPERATION}/iSTA/source/data_manager
)

target_link_libraries(
  icts_source_data_manager_adapter_sdc
  PUBLIC
  icts_source_data_manager_constraints
  PRIVATE
  idm
  icts_source_data_manager_config
  icts_source_data_manager_adapter_fast_sta_liberty_model
  icts_source_toolkit_logger
  liberty
  ista_interface
  ista_data_manager
)

if(DEBUG_ICTS_SOURCE_DATA_MANAGER_ADAPTER_SDC)
  if(MSVC)
    target_compile_options(icts_source_data_manager_adapter_sdc PRIVATE /Zi /Od /Ob0)
    target_link_options(icts_source_data_manager_adapter_sdc PRIVATE /DEBUG)
  else()
    target_compile_options(icts_source_data_manager_adapter_sdc PRIVATE -g3 -O0 -fno-inline -fno-omit-frame-pointer)
  endif()
endif()

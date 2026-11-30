set(ICTS_DATA_MANAGER_ADAPTER_FAST_STA_CLOCK_STATE ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA}/clock_state)
set(ICTS_DATA_MANAGER_ADAPTER_FAST_STA_CLOCK_TREE ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA}/clock_tree)
set(ICTS_DATA_MANAGER_ADAPTER_FAST_STA_LIBERTY ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA}/liberty)
set(ICTS_DATA_MANAGER_ADAPTER_FAST_STA_CLOCK_NET_PARASITIC ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA}/clock_net_parasitic)
set(ICTS_DATA_MANAGER_ADAPTER_FAST_STA_TIMING ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA}/timing)
set(ICTS_DATA_MANAGER_ADAPTER_FAST_STA_POWER ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA}/power)
set(ICTS_DATA_MANAGER_ADAPTER_FAST_STA_CLOCK_SIZING ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA}/clock_sizing)
set(ICTS_DATA_MANAGER_ADAPTER_FAST_STA_SEGMENT_CHAR ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA}/segment_char)

set(
  ICTS_DATA_MANAGER_ADAPTER_FAST_STA_INTERNAL_INCLUDE_DIRS
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA}
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_CLOCK_STATE}
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_CLOCK_TREE}
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_LIBERTY}
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_CLOCK_NET_PARASITIC}
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_TIMING}
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_POWER}
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_CLOCK_SIZING}
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_SEGMENT_CHAR}
)

add_library(
  icts_source_data_manager_adapter_fast_sta_liberty
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_LIBERTY}/FastSTALiberty.cc
)

add_library(
  icts_source_data_manager_adapter_fast_sta_liberty_model
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_LIBERTY}/FastSTACondition.cc
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_LIBERTY}/FastSTALibertyModel.cc
)

target_link_libraries(
  icts_source_data_manager_adapter_fast_sta_liberty
  PRIVATE
  icts_source_data_manager_adapter_fast_sta_liberty_model
  icts_source_data_manager_io
  icts_source_toolkit_logger
  liberty
)

target_include_directories(
  icts_source_data_manager_adapter_fast_sta_liberty
  PRIVATE
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_INTERNAL_INCLUDE_DIRS}
  ${ICTS_DATA_MANAGER}
  ${HOME_DATABASE}/parsers
)

target_include_directories(
  icts_source_data_manager_adapter_fast_sta_liberty_model
  PRIVATE
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_INTERNAL_INCLUDE_DIRS}
)

add_library(
  icts_source_data_manager_adapter_fast_sta_clock_net_parasitic
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_CLOCK_NET_PARASITIC}/FastSTAParasitics.cc
)

target_link_libraries(
  icts_source_data_manager_adapter_fast_sta_clock_net_parasitic
  PRIVATE
  icts_source_data_manager_config
  icts_source_data_manager_design
  icts_source_data_manager_io
  icts_source_data_manager_routing
  icts_source_toolkit_logger
)

target_include_directories(
  icts_source_data_manager_adapter_fast_sta_clock_net_parasitic
  PRIVATE
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_INTERNAL_INCLUDE_DIRS}
  ${ICTS_DATA_MANAGER}
)

add_library(
  icts_source_data_manager_adapter_fast_sta_clock_tree
  ${ICTS_DATA_MANAGER_ADAPTER_FAST_STA_CLOCK_TREE}/FastSTAClockTree.cc
)

add_subdirectory(liberty_model)
add_subdirectory(state)
add_subdirectory(liberty)
add_subdirectory(parasitics)
add_subdirectory(clock_tree)
add_subdirectory(timing)
add_subdirectory(power)
add_subdirectory(builder)
add_subdirectory(session)

add_library(icts_source_data_manager_adapter_fast_sta STATIC FastSTA.cc FastSTAClockGateResize.cc)

target_include_directories(icts_source_data_manager_adapter_fast_sta PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(
  icts_source_data_manager_adapter_fast_sta
  PUBLIC
  icts_source_data_manager_adapter_fast_sta_state
  PRIVATE
  icts_source_data_manager_adapter_fast_sta_session
  icts_source_data_manager_adapter_fast_sta_builder
  icts_source_data_manager_adapter_fast_sta_power
  icts_source_data_manager_adapter_fast_sta_timing
  icts_source_data_manager_adapter_fast_sta_parasitics
  icts_source_data_manager_design
  icts_source_data_manager_io
  icts_source_toolkit_logger
  icts_source_toolkit_utility
)

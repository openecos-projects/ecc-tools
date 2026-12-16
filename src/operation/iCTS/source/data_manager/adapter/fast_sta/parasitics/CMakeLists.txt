add_library(
  icts_source_data_manager_adapter_fast_sta_parasitics
  STATIC
  FastSTAParasitics.cc
  FastSTAClockWire.cc
  FastSTAClockWireAccess.cc
  FastSTAClockWireCanonical.cc
  FastSTAClockWireCap.cc
  FastSTAClockWireLayers.cc
  FastSTAClockWirePhysical.cc
)

target_include_directories(
  icts_source_data_manager_adapter_fast_sta_parasitics
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
  icts_source_data_manager_adapter_fast_sta_parasitics
  PUBLIC
  icts_source_data_manager_adapter_fast_sta_state
  icts_source_data_manager_wire
  PRIVATE
  icts_source_data_manager_design
  icts_source_data_manager_io
  icts_source_toolkit_logger
)

icts_add_test_executable(
  icts_test_data_manager_io
  SOURCES
    ${ICTS_TEST}/data_manager/io/ClockIgnoreLoadTest.cc
    ${ICTS_TEST}/data_manager/io/ClockGateResizeSurgicalTest.cc
    ${ICTS_TEST}/data_manager/io/ClockTreeWritebackInstAttributesTest.cc
    ${ICTS_TEST}/data_manager/io/IdbBulkDisconnectTest.cc
    ${ICTS_TEST}/data_manager/io/WrapperPinSlewLimitTest.cc
    ${ICTS_TEST}/data_manager/io/WrapperClockBufferGeometryTest.cc
    ${ICTS_TEST}/data_manager/io/WrapperPlacementTest.cc
    ${ICTS_TEST}/data_manager/io/WrapperRCTest.cc
    ${ICTS_TEST}/data_manager/io/WrapperTimingGraphTest.cc
    ${ICTS_TEST}/data_manager/io/Audit19ShardCTest.cc
    ${ICTS_TEST}/data_manager/io/RcModelProviderTest.cc
  LIBS
    icts_source_data_manager_wire
    icts_source_data_manager_adapter_fast_sta_builder
    icts_source_data_manager_adapter_fast_sta_state
    icts_source_module_synthesis_conditioning
    icts_source_module_synthesis
)

add_test(NAME icts_clock_gate_resize COMMAND icts_test_data_manager_io --gtest_filter=ClockGateResizeFixture.*)

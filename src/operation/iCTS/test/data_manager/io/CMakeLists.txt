icts_add_test_executable(
  icts_test_data_manager_io
  SOURCES
    ${ICTS_TEST}/data_manager/io/WrapperPinSlewLimitTest.cc
)

add_test(NAME icts_clock_gate_resize COMMAND icts_test_data_manager_io --gtest_filter=ClockGateResizeFixture.*)

icts_add_test_executable(
  icts_test_data_manager_config
  SOURCES
    ${ICTS_TEST}/data_manager/config/ConfigTest.cc
    ${ICTS_TEST}/data_manager/config/ConstraintBudgetsTest.cc
    ${ICTS_TEST}/data_manager/config/TclCTSConfigTest.cc
  LIBS
    tcl_icts
)

target_compile_definitions(icts_test_data_manager_config PRIVATE ICTS_GCD_CONFIG_FIXTURES="${PROJECT_SOURCE_DIR}/test/fixtures/gcd")

icts_add_test_executable(
  icts_test_data_manager_config
  SOURCES
    ${ICTS_TEST}/data_manager/config/ConfigTest.cc
    ${ICTS_TEST}/data_manager/config/ConstraintBudgetsTest.cc
)

# The ECCDB runtime exposes run_cts through its native commands. Keep the
# Tcl-specific contract where that frontend is linked.
if(TARGET tcl_icts)
  target_sources(icts_test_data_manager_config PRIVATE ${ICTS_TEST}/data_manager/config/TclCTSConfigTest.cc)
  target_link_libraries(icts_test_data_manager_config PRIVATE tcl_icts)
endif()

target_compile_definitions(icts_test_data_manager_config PRIVATE ICTS_GCD_CONFIG_FIXTURES="${PROJECT_SOURCE_DIR}/test/fixtures/gcd")

add_subdirectory(fixture)

icts_add_test_executable(
  icts_test_data_manager_design
  SOURCES
    ${ICTS_TEST}/data_manager/design/ClockDAGTest.cc
    ${ICTS_TEST}/data_manager/design/InstEditAuthorityTest.cc
  LIBS
    icts_source_module_synthesis_conditioning
    icts_source_module_synthesis_realization
)

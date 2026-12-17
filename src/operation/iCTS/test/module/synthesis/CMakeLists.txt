add_subdirectory(htree)

icts_add_test_executable(
  icts_test_module_synthesis
  SOURCES
    ${ICTS_TEST}/module/synthesis/TopologyTest.cc
)

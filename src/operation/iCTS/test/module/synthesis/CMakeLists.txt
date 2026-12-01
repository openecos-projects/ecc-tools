icts_add_test_executable(
  UnifiedClusterTest
  SOURCES
    ${ICTS_TEST}/module/synthesis/UnifiedClusterTest.cc
  LIBS
    icts_source_module_synthesis_unified_cluster
    icts_source_module_routing
)

icts_add_test_executable(
  UnifiedOptTest
  SOURCES
    ${ICTS_TEST}/module/synthesis/UnifiedOptTest.cc
  LIBS
    icts_source_module_synthesis_unified_opt
)

icts_add_test_executable(
  icts_test_module_synthesis
  SOURCES
    ${ICTS_TEST}/module/synthesis/TopologyTest.cc
)
target_link_libraries(icts_test_module_synthesis PUBLIC icts_source_module_synthesis)

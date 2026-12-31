icts_add_test_executable(
  UnifiedClusterTest
  SOURCES
    ${ICTS_TEST}/module/synthesis/UnifiedClusterTest.cc
  LIBS
    icts_source_module_synthesis_clustering
    icts_source_module_routing
)

icts_add_test_executable(
  CorridorTrunkSegmentationTest
  SOURCES
    ${ICTS_TEST}/module/synthesis/CorridorTrunkSegmentationTest.cc
  LIBS
    icts_source_module_synthesis_clustering
    icts_source_module_routing
)

icts_add_test_executable(
  UnifiedOptTest
  SOURCES
    ${ICTS_TEST}/module/synthesis/UnifiedOptTest.cc
    ${ICTS_TEST}/module/synthesis/ClockGateTrialRecoveryTest.cc
    ${ICTS_TEST}/module/synthesis/ClockGateTrialTest.cc
  LIBS
    icts_source_module_synthesis_clustering
    icts_source_module_synthesis_optimization
)

icts_add_test_executable(
  Audit19SynthesisTest
  SOURCES
    ${ICTS_TEST}/module/synthesis/Audit19SynthesisTest.cc
  LIBS
    icts_source_module_synthesis_clustering
    icts_source_module_synthesis_optimization
)

icts_add_test_executable(
  icts_test_module_synthesis
  SOURCES
    ${ICTS_TEST}/module/synthesis/TopologyTest.cc
  LIBS
    icts_source_module_synthesis_realization
)

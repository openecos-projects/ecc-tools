# ***************************************************************************************
# Copyright (c) 2023-2025 Peng Cheng Laboratory
# Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
# Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
#
# iEDA is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
# http://license.coscl.org.cn/MulanPSL2
#
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
#
# See the Mulan PSL v2 for more details.
# ***************************************************************************************

icts_add_test_executable(
  UnifiedClusterTest
  SOURCES
    ${ICTS_TEST}/module/synthesis/UnifiedClusterTest.cc
    ${ICTS_TEST}/module/synthesis/ClusterTimingMastersTest.cc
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

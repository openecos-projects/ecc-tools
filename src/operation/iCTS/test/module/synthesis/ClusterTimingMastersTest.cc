// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <gtest/gtest.h>

#include <memory>
#include <span>

#include "UnifiedClusterFixture.hh"
namespace icts::clustering::test {
TEST(UnifiedCluster, BufferedBuildUsesTimingMastersWhenInputMastersAreEmpty)
{
  ClusterFixture fixture({0, 40}, 4U);
  fixture.input.root_ignore_fanout = 3U;
  for (const int x : {20, 30, 40})
    fixture.addLoad({x, 40});

  auto clamped = makeMaster();
  clamped.input_limits.slew_ns = {0.1, 0.1};
  clamped.output_limits.slew_ns = {0.1, 0.1};
  const auto timing = StageTimingModel::calibrateTopology(std::span<const DriverMaster>(&clamped, 1U), fixture.input.route_rc, fixture.input.max_cap_pf,
                                                          fixture.input.max_slew_ns, fixture.input.max_slew_ns);
  if (!timing) {
    FAIL() << "Topology calibration failed";
  }
  fixture.input.masters.clear();
  fixture.input.timing = std::make_shared<const StageTimingModel>(*timing);

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  ASSERT_FALSE(result.output.inserted_insts.empty());
  const auto& driver = fixture.input.timing->masters().front().driver;
  const auto input_limit = driver.input_limits.slew_ns[0];
  const auto output_limit = driver.output_limits.slew_ns[0];
  if (!input_limit || !output_limit) {
    FAIL() << "Missing driver limits";
  }
  EXPECT_DOUBLE_EQ(*input_limit, 0.1);
  EXPECT_DOUBLE_EQ(*output_limit, 0.1);
}
}  // namespace icts::clustering::test

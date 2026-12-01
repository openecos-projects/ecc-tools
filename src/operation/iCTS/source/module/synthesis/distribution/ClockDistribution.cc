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
/**
 * @file ClockDistribution.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-30
 * @brief CTS clock source, root, and sink-domain distribution preparation implementation.
 */

#include "synthesis/distribution/ClockDistribution.hh"

#include <utility>

#include "design/Clock.hh"
#include "design/Pin.hh"
#include "synthesis/realization/ClockTreeRealization.hh"

namespace icts {

auto ClockDistribution::partitionSinkDomains(const Clock& clock) -> ClockDistributionPartition
{
  return partitionSinkDomains(clock.get_loads());
}

auto ClockDistribution::partitionSinkDomains(const std::vector<Pin*>& sinks) -> ClockDistributionPartition
{
  ClockDistributionPartition partition;
  auto sink_partition = ClockTreeRealization::partitionClockSinks(sinks);
  partition.macro_sinks = std::move(sink_partition.macro_sinks);
  partition.regular_sinks = std::move(sink_partition.regular_sinks);
  partition.valid_sink_count = partition.macro_sinks.size() + partition.regular_sinks.size();
  return partition;
}

}  // namespace icts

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
 * @file SinkClassifier.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-30
 * @brief Partitions valid clock sinks into macro and regular domains.
 */

#include "synthesis/conditioning/SinkClassifier.hh"

#include "design/Clock.hh"
#include "design/Inst.hh"
#include "design/Pin.hh"

namespace icts {

auto SinkClassifier::partitionClockSinks(const Clock& clock) -> ClockSinkPartition
{
  return partitionClockSinks(clock.get_loads());
}

auto SinkClassifier::partitionClockSinks(const std::vector<Pin*>& sinks) -> ClockSinkPartition
{
  ClockSinkPartition partition;
  partition.macro_sinks.reserve(sinks.size());
  partition.regular_sinks.reserve(sinks.size());

  for (auto* sink : sinks) {
    if (sink == nullptr) {
      continue;
    }

    const auto* inst = sink->get_inst();
    if (inst != nullptr && inst->is_macro_block()) {
      partition.macro_sinks.push_back(sink);
    } else {
      partition.regular_sinks.push_back(sink);
    }
  }
  partition.valid_sink_count = partition.macro_sinks.size() + partition.regular_sinks.size();
  return partition;
}

}  // namespace icts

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
 * @file WrapperClockReader.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief Clock readback helpers for the iCTS wrapper
 */
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Logger.hh"
#include "Wrapper.hh"
#include "CtsDesignSource.hh"
#include "adapter/sdc/clock_trace/ClockTrace.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"

namespace icts {

auto Wrapper::readClocks(Design& design, const std::vector<std::pair<std::string, std::string>>& clock_net_pairs) -> bool
{
  if (_source != nullptr) {
    std::vector<ClockTraceClockTarget> targets;
    targets.reserve(clock_net_pairs.size());
    for (const auto& [clock_name, net_name] : clock_net_pairs) {
      targets.push_back(ClockTraceClockTarget{.clock_name = clock_name, .clock_net_name = net_name});
    }
    return readTraceClockTargets(design, targets);
  }
  return false;
}

auto Wrapper::readTraceClockTargets(Design& design, const std::vector<ClockTraceClockTarget>& clock_targets) -> bool
{
  clearCtsBindings();
  if (!_source || !_source->readTraceClockTargets(design, clock_targets)) {
    return false;
  }
  for (const auto* net : design.get_nets()) {
    _clock_net_names.insert(net->get_name());
  }
  return true;
}

}  // namespace icts

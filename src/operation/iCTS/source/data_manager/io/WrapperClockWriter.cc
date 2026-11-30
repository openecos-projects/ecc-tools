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
 * @file WrapperClockWriter.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief Clock-tree materialization helpers for the iCTS iDB wrapper.
 */
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Logger.hh"
#include "Wrapper.hh"
#include "CtsDesignSource.hh"
#include "design/Clock.hh"
#include "design/ClockDAG.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/InstEditAuthority.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "geometry/Point.hh"

namespace icts {

auto Wrapper::writeClock(Design& design, Clock& clock) -> bool
{
  if (_design_source != nullptr) {
    return _design_source->writeClocks(design, {&clock}).success;
  }
  return false;
}

auto Wrapper::writeClocksDetailed(Design& design, const std::vector<Clock*>& clocks) -> WrapperWriteSummary
{
  if (_design_source != nullptr) {
    return _design_source->writeClocks(design, clocks);
  }
  return {};
}

auto Wrapper::writeClocks(Design& design, const std::vector<Clock*>& clocks) -> bool
{
  return CtsClockIdbWriter(*this, design).writeClocksDetailed(clocks, technology, routes);
}

}  // namespace icts

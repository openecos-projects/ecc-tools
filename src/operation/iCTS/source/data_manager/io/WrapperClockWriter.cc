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
 * @brief Clock-tree materialization helpers for the iCTS wrapper.
 */
#include "CtsDesignSource.hh"

namespace icts {

auto Wrapper::writeClocksDetailed(Design& design, const std::vector<Clock*>& clocks, const ClockWireTechnology* technology,
                                 std::span<const FastStaParasiticNetFact> routes) -> WrapperWriteSummary
{
  if (!_source) {
    return {.reason = "cts_design_source_not_ready"};
  }
  auto result = _source->writeClocks(design, clocks, technology, routes, this);
  if (result.success) {
    clearClockWireGeometry();
    clearCtsBindings();
  }
  return result;
}

}  // namespace icts

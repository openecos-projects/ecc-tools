// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
// SPDX-License-Identifier: MulanPSL-2.0
#include "WrapperLogicTimingHelpers.hh"

namespace icts {

auto MakeFluteCoordinates(std::span<const std::pair<int32_t, int32_t>> locations) -> std::vector<FluteCoordinate>
{
  std::vector<FluteCoordinate> result;
  result.reserve(locations.size());
  for (const auto& [x, y] : locations) {
    result.emplace_back(x, y);
  }
  return result;
}

}  // namespace icts

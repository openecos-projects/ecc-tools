// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "GridNeighborhood.hpp"
#include "TopoEdge.hpp"
#include "grid/PatternGrid.hpp"

namespace ircx {

struct DirectedCoupling
{
  int32_t first = 0;
  int32_t second = 0;
  int32_t corner = 0;
  int32_t lo = 0;
  int32_t hi = 0;
  double cap = 0.0;
};

struct GridSection
{
  int32_t lo = 0;
  int32_t hi = 0;
  TopoEdge* lower = nullptr;
  TopoEdge* upper = nullptr;
  double width = 0.0;
  double lower_spacing = 0.0;
  double upper_spacing = 0.0;
};

// Per-extraction transient state owned on the stack during CapExtractor::extract().
struct CEModel
{
  std::unique_ptr<pattern::GridNeighborhood> neighborhood;
  std::shared_ptr<const pattern::PatternGrid> grid;
  std::shared_ptr<const pattern::PatternGrid> grid_override;
  std::unordered_map<const TopoEdge*, std::vector<GridSection>> sections;
  std::vector<std::vector<DirectedCoupling>> directed;
};

}  // namespace ircx

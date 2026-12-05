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
#pragma once

#include <cstdint>
#include <vector>

#include "GRGridGraph.hpp"
#include "GRParams.hpp"
#include "GridMap.hpp"

namespace irt {

class GRSupplyTrial
{
 public:
  void clear();
  void capture(const GRGridGraph& grid);
  void smooth(const GRParams& params);
  void applyReserve(GRGridGraph& grid, const GRParams& params) const;
  double getSmoothedUsage(int32_t layer_idx, int32_t x, int32_t y) const;

 private:
  double getReserveTrack(const GRWireEdge& edge, double smoothed_usage, const GRParams& params) const;

  std::vector<GridMap<double>> usage_list_;
  std::vector<GridMap<double>> smoothed_list_;
};

}  // namespace irt

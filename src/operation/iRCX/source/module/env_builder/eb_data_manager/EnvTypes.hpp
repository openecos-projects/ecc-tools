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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <climits>
#include <cstdint>
#include <vector>

namespace ircx {

class TopoEdge;

struct EnvAxis
{
  int32_t origin = -1;
  int32_t count = -1;
  int32_t step = -1;
};

struct EnvTrackOverlap
{
  int32_t start_coord = -1;
  int32_t end_coord = -1;
  int32_t spacing = INT32_MAX;
  TopoEdge* edge = nullptr;
};

struct EnvPixelOverlap
{
  int32_t start_coord = -1;
  int32_t end_coord = -1;

  bool empty() const { return !(start_coord < end_coord); }
};

struct EnvLayerPixelOverlapList
{
  int32_t layer_idx = -1;
  std::vector<EnvPixelOverlap> pixel_overlaps;
};

}  // namespace ircx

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

#include <cstdint>
#include <vector>

#include "EnvTypes.hpp"
#include "LineSegment.hpp"
#include "TopoEdge.hpp"

namespace ircx {

class EnvPixelGrid
{
 public:
  bool init(EnvAxis x_axis, EnvAxis y_axis);
  void addTopoEdge(TopoEdge& edge);
  std::vector<EnvPixelOverlap> getOverlapList(const LineSegment& line_segment) const;

 private:
  int32_t getXIdxByCoord(int32_t coord) const { return (coord - _x_axis.origin) / _x_axis.step; }
  int32_t getYIdxByCoord(int32_t coord) const { return (coord - _y_axis.origin) / _y_axis.step; }
  int32_t getXCoordByIdx(int32_t idx) const { return _x_axis.origin + idx * _x_axis.step; }
  int32_t getYCoordByIdx(int32_t idx) const { return _y_axis.origin + idx * _y_axis.step; }
  int32_t getAxisIdxByCoord(int32_t coord, bool is_horizontal) const { return is_horizontal ? getXIdxByCoord(coord) : getYIdxByCoord(coord); }
  int32_t getAxisCoordByIdx(int32_t idx, bool is_horizontal) const { return is_horizontal ? getXCoordByIdx(idx) : getYCoordByIdx(idx); }
  bool isXIdxValid(int32_t x_idx) const { return 0 <= x_idx && x_idx < _x_axis.count; }
  bool isYIdxValid(int32_t y_idx) const { return 0 <= y_idx && y_idx < _y_axis.count; }
  bool isAxisIdxValid(int32_t axis_idx, bool is_horizontal) const { return is_horizontal ? isXIdxValid(axis_idx) : isYIdxValid(axis_idx); }
  bool isConductor(int32_t axis_idx, int32_t fixed_idx, bool is_horizontal) const;
  std::vector<EnvPixelOverlap> collectConductorRuns(int32_t start_coord, int32_t end_coord, int32_t fixed_idx, bool is_horizontal) const;
  void appendConductorRun(std::vector<EnvPixelOverlap>& overlaps, int32_t start_coord, int32_t end_coord, bool is_horizontal,
                          int32_t start_idx, int32_t end_idx_exclusive) const;

  std::vector<std::vector<bool>> _pixel_is_conductor_map;
  EnvAxis _x_axis;
  EnvAxis _y_axis;
};

}  // namespace ircx

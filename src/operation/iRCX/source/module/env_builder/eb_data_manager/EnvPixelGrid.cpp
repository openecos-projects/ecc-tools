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
#include "EnvPixelGrid.hpp"

#include <algorithm>

#include "Utility.hpp"

namespace ircx {

bool EnvPixelGrid::init(EnvAxis x_axis, EnvAxis y_axis)
{
  _x_axis = x_axis;
  _y_axis = y_axis;
  if (_x_axis.count <= 0 || _y_axis.count <= 0 || _x_axis.step <= 0 || _y_axis.step <= 0) {
    return false;
  }
  _pixel_is_conductor_map.assign(_x_axis.count, std::vector<bool>(_y_axis.count, false));
  return true;
}

void EnvPixelGrid::addTopoEdge(TopoEdge& edge)
{
  if (_pixel_is_conductor_map.empty() || _pixel_is_conductor_map.front().empty()) {
    if (!init(_x_axis, _y_axis)) {
      return;
    }
  }

  const GTLRectInt& edge_shape = edge.get_shape();
  const int32_t x_start_coord = RCXUTIL.minX(edge_shape);
  const int32_t y_start_coord = RCXUTIL.minY(edge_shape);
  const int32_t x_end_coord = RCXUTIL.maxX(edge_shape);
  const int32_t y_end_coord = RCXUTIL.maxY(edge_shape);
  if (x_start_coord >= x_end_coord || y_start_coord >= y_end_coord) {
    return;
  }

  const int32_t x_start_idx = getXIdxByCoord(x_start_coord);
  const int32_t y_start_idx = getYIdxByCoord(y_start_coord);
  const int32_t x_end_idx = getXIdxByCoord(x_end_coord);
  const int32_t y_end_idx = getYIdxByCoord(y_end_coord);
  if (!isXIdxValid(x_start_idx) || !isYIdxValid(y_start_idx) || !isXIdxValid(x_end_idx) || !isYIdxValid(y_end_idx)) {
    return;
  }

  for (int32_t x_idx = x_start_idx; x_idx <= x_end_idx; ++x_idx) {
    for (int32_t y_idx = y_start_idx; y_idx <= y_end_idx; ++y_idx) {
      _pixel_is_conductor_map[x_idx][y_idx] = true;
    }
  }
}

std::vector<EnvPixelOverlap> EnvPixelGrid::getOverlapList(const LineSegment& line_segment) const
{
  if (_pixel_is_conductor_map.empty() || _pixel_is_conductor_map.front().empty()) {
    return {};
  }

  const bool is_horizontal = line_segment.get_is_horizontal();
  const int32_t fixed_coord = line_segment.get_coord();
  int32_t start_coord = line_segment.get_lower();
  int32_t end_coord = line_segment.get_upper();
  RCXUTIL.normalizeInterval(start_coord, end_coord);

  if (is_horizontal) {
    const int32_t fixed_y_idx = getYIdxByCoord(fixed_coord);
    if (!isYIdxValid(fixed_y_idx)) {
      return {};
    }
    return collectConductorRuns(start_coord, end_coord, fixed_y_idx, true);
  }

  const int32_t fixed_x_idx = getXIdxByCoord(fixed_coord);
  if (!isXIdxValid(fixed_x_idx)) {
    return {};
  }
  return collectConductorRuns(start_coord, end_coord, fixed_x_idx, false);
}

bool EnvPixelGrid::isConductor(int32_t axis_idx, int32_t fixed_idx, bool is_horizontal) const
{
  if (!isAxisIdxValid(axis_idx, is_horizontal)) {
    return false;
  }
  return is_horizontal ? _pixel_is_conductor_map[axis_idx][fixed_idx] : _pixel_is_conductor_map[fixed_idx][axis_idx];
}

std::vector<EnvPixelOverlap> EnvPixelGrid::collectConductorRuns(int32_t start_coord, int32_t end_coord, int32_t fixed_idx,
                                                                bool is_horizontal) const
{
  std::vector<EnvPixelOverlap> overlaps;
  if (start_coord >= end_coord) {
    return overlaps;
  }

  const int32_t start_idx = getAxisIdxByCoord(start_coord, is_horizontal);
  const int32_t end_idx = getAxisIdxByCoord(end_coord, is_horizontal) + 1;
  if (start_idx > end_idx) {
    return overlaps;
  }

  bool is_conductor = isConductor(start_idx, fixed_idx, is_horizontal);
  int32_t run_start_idx = start_idx;
  for (int32_t idx = start_idx + 1; idx <= end_idx; ++idx) {
    const bool current = isConductor(idx, fixed_idx, is_horizontal);
    if (current != is_conductor) {
      if (is_conductor) {
        appendConductorRun(overlaps, start_coord, end_coord, is_horizontal, run_start_idx, idx);
      }
      run_start_idx = idx;
      is_conductor = current;
    }
  }
  if (is_conductor) {
    appendConductorRun(overlaps, start_coord, end_coord, is_horizontal, run_start_idx, end_idx + 1);
  }
  return overlaps;
}

void EnvPixelGrid::appendConductorRun(std::vector<EnvPixelOverlap>& overlaps, int32_t start_coord, int32_t end_coord, bool is_horizontal,
                                      int32_t start_idx, int32_t end_idx_exclusive) const
{
  if (end_idx_exclusive <= start_idx) {
    return;
  }
  const int32_t overlap_start = RCXUTIL.getIntervalMidpoint(getAxisCoordByIdx(start_idx, is_horizontal), getAxisCoordByIdx(start_idx + 1, is_horizontal));
  const int32_t overlap_end
      = RCXUTIL.getIntervalMidpoint(getAxisCoordByIdx(end_idx_exclusive - 1, is_horizontal), getAxisCoordByIdx(end_idx_exclusive, is_horizontal));
  const EnvPixelOverlap clipped{std::max(overlap_start, start_coord), std::min(overlap_end, end_coord)};
  if (!clipped.empty()) {
    overlaps.push_back(clipped);
  }
}

}  // namespace ircx

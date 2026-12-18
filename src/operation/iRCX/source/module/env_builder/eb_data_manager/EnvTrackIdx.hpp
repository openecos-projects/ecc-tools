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
#include <set>
#include <vector>

#include "EnvTypes.hpp"
#include "LineSegment.hpp"
#include "TopoEdge.hpp"

namespace ircx {

struct EnvEdgeByCoordAsc
{
  bool operator()(const TopoEdge* lhs, const TopoEdge* rhs) const;
};

class EnvTrackIdx
{
 public:
  using EnvEdgeSet = std::set<TopoEdge*, EnvEdgeByCoordAsc>;

  bool init(EnvAxis track_axis, EnvAxis bucket_axis);
  void addTopoEdge(TopoEdge& edge);
  std::vector<EnvTrackOverlap> getOverlapList(const LineSegment& line_segment, int32_t search_track_num) const;

 private:
  int32_t getTrackIdxByCoord(int32_t coord) const { return (coord - _track_axis.origin) / _track_axis.step; }
  int32_t getBucketIdxByCoord(int32_t coord) const { return (coord - _bucket_axis.origin) / _bucket_axis.step; }
  bool isTrackIdxValid(int32_t track_idx) const { return 0 <= track_idx && track_idx < _track_axis.count; }
  bool isBucketIdxValid(int32_t bucket_idx) const { return 0 <= bucket_idx && bucket_idx < _bucket_axis.count; }

  std::vector<std::vector<EnvEdgeSet>> _track_bucket_list;
  EnvAxis _track_axis;
  EnvAxis _bucket_axis;
};

}  // namespace ircx

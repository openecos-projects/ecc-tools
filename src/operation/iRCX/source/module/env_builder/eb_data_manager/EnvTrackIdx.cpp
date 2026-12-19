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
#include "EnvTrackIdx.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>

#include "Utility.hpp"

namespace ircx {
namespace {

void consumeEdge(TopoEdge* edge, int32_t track_coord, std::vector<IntervalRange<int32_t>>& remaining_intervals,
                 std::vector<EnvTrackOverlap>& overlaps)
{
  if (edge == nullptr) {
    return;
  }

  int32_t edge_start = edge->get_line_segment().get_lower();
  int32_t edge_end = edge->get_line_segment().get_upper();
  RCXUTIL.normalizeInterval(edge_start, edge_end);

  std::vector<EnvTrackOverlap> matched;
  const int32_t spacing = std::abs(edge->get_line_segment().get_coord() - track_coord);
  for (const IntervalRange<int32_t>& remaining : remaining_intervals) {
    if (!RCXUTIL.isIntervalOverlap(edge_start, edge_end, remaining.get_start(), remaining.get_end())) {
      continue;
    }
    const IntervalRange<int32_t> overlap = RCXUTIL.getIntervalIntersection(edge_start, edge_end, remaining.get_start(), remaining.get_end());
    if (overlap.get_start() < overlap.get_end()) {
      matched.push_back(EnvTrackOverlap{overlap.get_start(), overlap.get_end(), spacing, edge});
    }
  }
  if (matched.empty()) {
    return;
  }

  overlaps.insert(overlaps.end(), matched.begin(), matched.end());
  for (const EnvTrackOverlap& overlap : matched) {
    remaining_intervals = RCXUTIL.subtractInterval(remaining_intervals, overlap.start_coord, overlap.end_coord);
    if (remaining_intervals.empty()) {
      break;
    }
  }
}

}  // namespace

bool EnvEdgeByCoordAsc::operator()(const TopoEdge* lhs, const TopoEdge* rhs) const
{
  if (lhs == rhs) {
    return false;
  }
  if (lhs == nullptr || rhs == nullptr) {
    return lhs == nullptr;
  }
  if (lhs->get_line_segment().get_coord() != rhs->get_line_segment().get_coord()) {
    return lhs->get_line_segment().get_coord() < rhs->get_line_segment().get_coord();
  }
  if (lhs->get_is_special_net() != rhs->get_is_special_net()) {
    return lhs->get_is_special_net() < rhs->get_is_special_net();
  }
  if (lhs->get_net_idx() != rhs->get_net_idx()) {
    return lhs->get_net_idx() < rhs->get_net_idx();
  }
  return lhs->get_edge_idx() < rhs->get_edge_idx();
}

bool EnvTrackIdx::init(EnvAxis track_axis, EnvAxis bucket_axis)
{
  _track_axis = track_axis;
  _bucket_axis = bucket_axis;
  if (_track_axis.count <= 0 || _track_axis.step <= 0 || _bucket_axis.count <= 0 || _bucket_axis.step <= 0) {
    return false;
  }
  _track_bucket_list.assign(_track_axis.count, std::vector<EnvEdgeSet>(_bucket_axis.count));
  return true;
}

void EnvTrackIdx::addTopoEdge(TopoEdge& edge)
{
  int32_t start_coord = edge.get_line_segment().get_lower();
  int32_t end_coord = edge.get_line_segment().get_upper();
  RCXUTIL.normalizeInterval(start_coord, end_coord);

  const int32_t track_idx = getTrackIdxByCoord(edge.get_line_segment().get_coord());
  const int32_t start_bucket_idx = getBucketIdxByCoord(start_coord);
  const int32_t end_bucket_idx = getBucketIdxByCoord(end_coord - 1);
  if (!isTrackIdxValid(track_idx) || !isBucketIdxValid(start_bucket_idx) || !isBucketIdxValid(end_bucket_idx)) {
    return;
  }

  for (int32_t bucket_idx = start_bucket_idx; bucket_idx <= end_bucket_idx; ++bucket_idx) {
    _track_bucket_list[track_idx][bucket_idx].insert(&edge);
  }
}

std::vector<EnvTrackOverlap> EnvTrackIdx::getOverlapList(const LineSegment& line_segment, int32_t search_track_num) const
{
  std::vector<EnvTrackOverlap> track_overlap_list;
  if (search_track_num == 0) {
    return track_overlap_list;
  }

  int32_t start_coord = line_segment.get_lower();
  int32_t end_coord = line_segment.get_upper();
  RCXUTIL.normalizeInterval(start_coord, end_coord);
  if (!RCXUTIL.isIntervalValid(start_coord, end_coord)) {
    return track_overlap_list;
  }

  const int32_t track_coord = line_segment.get_coord();
  const int32_t base_track_idx = getTrackIdxByCoord(track_coord);
  if (!isTrackIdxValid(base_track_idx)) {
    return track_overlap_list;
  }

  std::vector<IntervalRange<int32_t>> remaining_intervals;
  remaining_intervals.emplace_back(start_coord, end_coord);

  const int32_t direction_step = (search_track_num > 0) ? 1 : -1;
  const int32_t tracks_to_search = std::abs(search_track_num);

  for (int32_t step = 0; step < tracks_to_search && !remaining_intervals.empty(); ++step) {
    const int32_t track_idx = base_track_idx + step * direction_step;
    if (!isTrackIdxValid(track_idx)) {
      break;
    }

    EnvEdgeSet candidates;
    for (const IntervalRange<int32_t>& remaining : remaining_intervals) {
      int32_t start_bucket = getBucketIdxByCoord(remaining.get_start());
      int32_t end_bucket = getBucketIdxByCoord(remaining.get_end() - 1);
      if (start_bucket > end_bucket) {
        std::swap(start_bucket, end_bucket);
      }
      if (!isBucketIdxValid(start_bucket) || !isBucketIdxValid(end_bucket)) {
        continue;
      }
      for (int32_t bucket_idx = start_bucket; bucket_idx <= end_bucket; ++bucket_idx) {
        const EnvEdgeSet& bucket = _track_bucket_list[track_idx][bucket_idx];
        candidates.insert(bucket.begin(), bucket.end());
      }
    }
    if (candidates.empty()) {
      continue;
    }

    if (direction_step > 0) {
      auto it = candidates.begin();
      while (it != candidates.end() && (*it)->get_line_segment().get_coord() <= track_coord) {
        ++it;
      }
      for (; it != candidates.end() && !remaining_intervals.empty(); ++it) {
        consumeEdge(*it, track_coord, remaining_intervals, track_overlap_list);
      }
    } else {
      auto it = candidates.begin();
      while (it != candidates.end() && (*it)->get_line_segment().get_coord() < track_coord) {
        ++it;
      }
      for (auto rit = std::make_reverse_iterator(it); rit != candidates.rend() && !remaining_intervals.empty(); ++rit) {
        consumeEdge(*rit, track_coord, remaining_intervals, track_overlap_list);
      }
    }
  }

  for (const IntervalRange<int32_t>& remaining : remaining_intervals) {
    track_overlap_list.push_back(EnvTrackOverlap{remaining.get_start(), remaining.get_end(), INT32_MAX, nullptr});
  }
  return track_overlap_list;
}

}  // namespace ircx

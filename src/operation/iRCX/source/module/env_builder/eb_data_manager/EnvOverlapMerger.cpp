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
#include "EnvOverlapMerger.hpp"

#include <algorithm>
#include <climits>

#include "TopoEdge.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {

bool isTrackOverlapLess(const EnvTrackOverlap& lhs, const EnvTrackOverlap& rhs)
{
  if (lhs.start_coord != rhs.start_coord) {
    return lhs.start_coord < rhs.start_coord;
  }
  if (lhs.end_coord != rhs.end_coord) {
    return lhs.end_coord < rhs.end_coord;
  }
  if (lhs.edge != rhs.edge) {
    if (lhs.edge == nullptr || rhs.edge == nullptr) {
      return lhs.edge == nullptr;
    }
    if (lhs.edge->get_is_special_net() != rhs.edge->get_is_special_net()) {
      return lhs.edge->get_is_special_net() < rhs.edge->get_is_special_net();
    }
    if (lhs.edge->get_net_idx() != rhs.edge->get_net_idx()) {
      return lhs.edge->get_net_idx() < rhs.edge->get_net_idx();
    }
    return lhs.edge->get_edge_idx() < rhs.edge->get_edge_idx();
  }
  return lhs.spacing < rhs.spacing;
}

void appendTrackOverlap(std::vector<EnvTrackOverlap>& list, const EnvTrackOverlap& overlap)
{
  if (!(overlap.start_coord < overlap.end_coord)) {
    return;
  }
  if (!list.empty() && list.back().end_coord == overlap.start_coord && list.back().edge == overlap.edge
      && list.back().spacing == overlap.spacing) {
    list.back().end_coord = overlap.end_coord;
    return;
  }
  list.push_back(overlap);
}

std::vector<EnvTrackOverlap> normalizeTrackOverlaps(int32_t start_coord, int32_t end_coord,
                                                    const std::vector<EnvTrackOverlap>& input)
{
  std::vector<EnvTrackOverlap> clipped;
  clipped.reserve(input.size());
  for (const EnvTrackOverlap& overlap : input) {
    const int32_t lo = std::max(start_coord, overlap.start_coord);
    const int32_t hi = std::min(end_coord, overlap.end_coord);
    if (lo < hi) {
      clipped.push_back(EnvTrackOverlap{lo, hi, overlap.spacing, overlap.edge});
    }
  }
  std::sort(clipped.begin(), clipped.end(), isTrackOverlapLess);

  std::vector<EnvTrackOverlap> normalized;
  int32_t cursor = start_coord;
  for (const EnvTrackOverlap& overlap : clipped) {
    if (cursor < overlap.start_coord) {
      appendTrackOverlap(normalized, EnvTrackOverlap{cursor, overlap.start_coord, INT32_MAX, nullptr});
    }
    appendTrackOverlap(normalized, overlap);
    cursor = overlap.end_coord;
  }
  if (cursor < end_coord) {
    appendTrackOverlap(normalized, EnvTrackOverlap{cursor, end_coord, INT32_MAX, nullptr});
  }
  if (normalized.empty()) {
    normalized.push_back(EnvTrackOverlap{start_coord, end_coord, INT32_MAX, nullptr});
  }
  return normalized;
}

void appendEdgeEnvInterval(std::vector<EdgeEnvInterval>& intervals, int32_t start_coord, int32_t end_coord,
                           const EnvTrackOverlap& lower, const EnvTrackOverlap& upper)
{
  if (!(start_coord < end_coord)) {
    return;
  }
  if (!intervals.empty() && intervals.back().get_end_coord() == start_coord
      && intervals.back().get_lower_adjacent_edge() == lower.edge
      && intervals.back().get_upper_adjacent_edge() == upper.edge
      && intervals.back().get_lower_spacing() == lower.spacing
      && intervals.back().get_upper_spacing() == upper.spacing) {
    intervals.back().set_end_coord(end_coord);
    return;
  }

  EdgeEnvInterval interval;
  interval.set_start_coord(start_coord);
  interval.set_end_coord(end_coord);
  interval.set_lower_adjacent_edge(lower.edge);
  interval.set_upper_adjacent_edge(upper.edge);
  interval.set_lower_spacing(lower.spacing);
  interval.set_upper_spacing(upper.spacing);
  intervals.push_back(std::move(interval));
}

}  // namespace

std::vector<EdgeEnvInterval> mergeTrackOverlaps(int32_t start_coord, int32_t end_coord,
                                                const std::vector<EnvTrackOverlap>& lower_overlaps,
                                                const std::vector<EnvTrackOverlap>& upper_overlaps)
{
  if (start_coord > end_coord) {
    std::swap(start_coord, end_coord);
  }
  if (!(start_coord < end_coord)) {
    return {};
  }

  const auto lower = normalizeTrackOverlaps(start_coord, end_coord, lower_overlaps);
  const auto upper = normalizeTrackOverlaps(start_coord, end_coord, upper_overlaps);

  std::vector<EdgeEnvInterval> intervals;
  std::size_t lower_idx = 0;
  std::size_t upper_idx = 0;
  while (lower_idx < lower.size() && upper_idx < upper.size()) {
    const int32_t lo = std::max(lower[lower_idx].start_coord, upper[upper_idx].start_coord);
    const int32_t hi = std::min(lower[lower_idx].end_coord, upper[upper_idx].end_coord);
    if (lo < hi) {
      appendEdgeEnvInterval(intervals, lo, hi, lower[lower_idx], upper[upper_idx]);
    }
    if (lower[lower_idx].end_coord == hi) {
      ++lower_idx;
    }
    if (upper[upper_idx].end_coord == hi) {
      ++upper_idx;
    }
  }
  return intervals;
}

}  // namespace ircx

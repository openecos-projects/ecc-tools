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

std::vector<EnvPixelOverlap> normalizePixelOverlapList(int32_t start_coord, int32_t end_coord,
                                                       const std::vector<EnvPixelOverlap>& input)
{
  std::vector<EnvPixelOverlap> clipped;
  clipped.reserve(input.size());
  for (const EnvPixelOverlap& overlap : input) {
    const int32_t lo = std::max(start_coord, overlap.start_coord);
    const int32_t hi = std::min(end_coord, overlap.end_coord);
    if (lo < hi) {
      clipped.push_back(EnvPixelOverlap{lo, hi});
    }
  }
  std::sort(clipped.begin(), clipped.end(), [](const EnvPixelOverlap& lhs, const EnvPixelOverlap& rhs) {
    return lhs.start_coord != rhs.start_coord ? lhs.start_coord < rhs.start_coord : lhs.end_coord < rhs.end_coord;
  });

  std::vector<EnvPixelOverlap> merged;
  merged.reserve(clipped.size());
  for (const EnvPixelOverlap& overlap : clipped) {
    if (merged.empty() || merged.back().end_coord < overlap.start_coord) {
      merged.push_back(overlap);
    } else {
      merged.back().end_coord = std::max(merged.back().end_coord, overlap.end_coord);
    }
  }
  return merged;
}

std::vector<EnvLayerPixelOverlapList> normalizeLayerPixelOverlaps(int32_t start_coord, int32_t end_coord,
                                                                  const std::vector<EnvLayerPixelOverlapList>& input)
{
  std::vector<EnvLayerPixelOverlapList> result;
  result.reserve(input.size());
  for (const EnvLayerPixelOverlapList& layer : input) {
    if (layer.layer_idx == 0 || layer.layer_idx == -1) {
      continue;
    }
    auto overlaps = normalizePixelOverlapList(start_coord, end_coord, layer.pixel_overlaps);
    if (!overlaps.empty()) {
      result.push_back(EnvLayerPixelOverlapList{layer.layer_idx, std::move(overlaps)});
    }
  }
  return result;
}

int32_t countBreakpoints(const std::vector<EnvLayerPixelOverlapList>& layers)
{
  int32_t count = 0;
  for (const EnvLayerPixelOverlapList& layer : layers) {
    count += static_cast<int32_t>(layer.pixel_overlaps.size()) * 2;
  }
  return count;
}

void appendBreakpoints(const std::vector<EnvLayerPixelOverlapList>& layers, std::vector<int32_t>& breakpoints)
{
  for (const EnvLayerPixelOverlapList& layer : layers) {
    for (const EnvPixelOverlap& overlap : layer.pixel_overlaps) {
      breakpoints.push_back(overlap.start_coord);
      breakpoints.push_back(overlap.end_coord);
    }
  }
}

int32_t findFirstCoveringLayer(const std::vector<EnvLayerPixelOverlapList>& layers, std::vector<int32_t>& cursors,
                               int32_t start_coord, int32_t end_coord)
{
  for (std::size_t i = 0; i < layers.size(); ++i) {
    const auto& overlaps = layers[i].pixel_overlaps;
    int32_t& idx = cursors[i];
    while (idx < static_cast<int32_t>(overlaps.size()) && overlaps[idx].end_coord <= start_coord) {
      ++idx;
    }
    if (idx < static_cast<int32_t>(overlaps.size()) && overlaps[idx].start_coord < end_coord
        && overlaps[idx].end_coord > start_coord) {
      return layers[i].layer_idx;
    }
  }
  return 0;
}

void appendCrossLayerOverlap(int32_t start_coord, int32_t end_coord, int32_t below_layer_idx, int32_t above_layer_idx,
                             std::vector<CrossLayerOverlap>& out)
{
  if (!(start_coord < end_coord)) {
    return;
  }
  if (!out.empty() && out.back().get_end_coord() == start_coord && out.back().get_below_layer_idx() == below_layer_idx
      && out.back().get_above_layer_idx() == above_layer_idx) {
    out.back().set_end_coord(end_coord);
    return;
  }
  CrossLayerOverlap overlap;
  overlap.set_start_coord(start_coord);
  overlap.set_end_coord(end_coord);
  overlap.set_below_layer_idx(below_layer_idx);
  overlap.set_above_layer_idx(above_layer_idx);
  out.push_back(std::move(overlap));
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

std::vector<CrossLayerOverlap> mergePixelOverlaps(int32_t start_coord, int32_t end_coord,
                                                  const std::vector<EnvLayerPixelOverlapList>& lower_layers,
                                                  const std::vector<EnvLayerPixelOverlapList>& upper_layers)
{
  if (start_coord > end_coord) {
    std::swap(start_coord, end_coord);
  }
  if (!(start_coord < end_coord)) {
    return {};
  }

  const auto lower = normalizeLayerPixelOverlaps(start_coord, end_coord, lower_layers);
  const auto upper = normalizeLayerPixelOverlaps(start_coord, end_coord, upper_layers);

  std::vector<int32_t> breakpoints;
  breakpoints.reserve(2 + countBreakpoints(lower) + countBreakpoints(upper));
  breakpoints.push_back(start_coord);
  breakpoints.push_back(end_coord);
  appendBreakpoints(lower, breakpoints);
  appendBreakpoints(upper, breakpoints);
  RCXUTIL.sortAndUnique(breakpoints);
  if (breakpoints.size() < 2) {
    return {};
  }

  std::vector<int32_t> lower_cursors(lower.size(), 0);
  std::vector<int32_t> upper_cursors(upper.size(), 0);
  std::vector<CrossLayerOverlap> result;
  for (std::size_t i = 0; i + 1 < breakpoints.size(); ++i) {
    const int32_t lo = breakpoints[i];
    const int32_t hi = breakpoints[i + 1];
    if (!(lo < hi)) {
      continue;
    }
    const int32_t below = findFirstCoveringLayer(lower, lower_cursors, lo, hi);
    const int32_t above = findFirstCoveringLayer(upper, upper_cursors, lo, hi);
    if (below != 0 || above != 0) {
      appendCrossLayerOverlap(lo, hi, below, above, result);
    }
  }
  return result;
}

std::vector<CrossLayerOverlap> clipCrossLayerOverlaps(const std::vector<CrossLayerOverlap>& overlaps,
                                                      int32_t start_coord, int32_t end_coord)
{
  std::vector<CrossLayerOverlap> clipped;
  for (const CrossLayerOverlap& overlap : overlaps) {
    const int32_t lo = std::max(start_coord, overlap.get_start_coord());
    const int32_t hi = std::min(end_coord, overlap.get_end_coord());
    if (lo < hi) {
      appendCrossLayerOverlap(lo, hi, overlap.get_below_layer_idx(), overlap.get_above_layer_idx(), clipped);
    }
  }
  return clipped;
}

}  // namespace ircx

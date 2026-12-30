// SPDX-License-Identifier: MulanPSL-2.0
#include "GridBuilderInternal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace iemir::detail {

Point projectOntoWireCenterline(const WireSegment& segment, Point pt)
{
  const bool is_horizontal = segment.start.y == segment.end.y;
  const bool is_vertical = segment.start.x == segment.end.x;
  if (!(is_horizontal || is_vertical)) {
    throw std::runtime_error("The power wire segment is oblique!");
  }
  if (is_horizontal) {
    const int32_t lo = std::min(segment.start.x, segment.end.x);
    const int32_t hi = std::max(segment.start.x, segment.end.x);
    return {std::clamp(pt.x, lo, hi), segment.start.y};
  }
  const int32_t lo = std::min(segment.start.y, segment.end.y);
  const int32_t hi = std::max(segment.start.y, segment.end.y);
  return {segment.start.x, std::clamp(pt.y, lo, hi)};
}

bool isPointOnWireSegment(const WireSegment& segment, Point pt)
{
  const int64_t lo_half = segment.width / 2;
  const int64_t hi_half = (static_cast<int64_t>(segment.width) + 1) / 2;
  const int64_t min_x = std::min(segment.start.x, segment.end.x);
  const int64_t max_x = std::max(segment.start.x, segment.end.x);
  const int64_t min_y = std::min(segment.start.y, segment.end.y);
  const int64_t max_y = std::max(segment.start.y, segment.end.y);
  if (segment.start.y == segment.end.y) {
    return min_x <= pt.x && pt.x <= max_x
           && static_cast<int64_t>(segment.start.y) - lo_half <= pt.y
           && pt.y <= static_cast<int64_t>(segment.start.y) + hi_half;
  }
  if (segment.start.x == segment.end.x) {
    return min_y <= pt.y && pt.y <= max_y
           && static_cast<int64_t>(segment.start.x) - lo_half <= pt.x
           && pt.x <= static_cast<int64_t>(segment.start.x) + hi_half;
  }
  throw std::runtime_error("The power wire segment is oblique!");
}

bool parallelWireAbutmentBridge(const WireSegment& first, const WireSegment& second, Point& out_first,
                                Point& out_second, int32_t& out_bridge_width)
{
  const bool first_h = first.start.y == first.end.y;
  const bool first_v = first.start.x == first.end.x;
  const bool second_h = second.start.y == second.end.y;
  const bool second_v = second.start.x == second.end.x;
  if (!((first_h || first_v) && (second_h || second_v))) {
    throw std::runtime_error("The power wire segment is oblique!");
  }
  if (first_h && second_h && first.start.y != second.start.y) {
    const int64_t overlap_lo = std::max<int64_t>(std::min(first.start.x, first.end.x), std::min(second.start.x, second.end.x));
    const int64_t overlap_hi = std::min<int64_t>(std::max(first.start.x, first.end.x), std::max(second.start.x, second.end.x));
    if (overlap_lo > overlap_hi) {
      return false;
    }
    const int64_t f_lo_y = static_cast<int64_t>(first.start.y) - first.width / 2;
    const int64_t f_hi_y = static_cast<int64_t>(first.start.y) + (static_cast<int64_t>(first.width) + 1) / 2;
    const int64_t s_lo_y = static_cast<int64_t>(second.start.y) - second.width / 2;
    const int64_t s_hi_y = static_cast<int64_t>(second.start.y) + (static_cast<int64_t>(second.width) + 1) / 2;
    if (f_hi_y < s_lo_y || s_hi_y < f_lo_y) {
      return false;
    }
    const int32_t mid_x = static_cast<int32_t>((overlap_lo + overlap_hi) / 2);
    out_first = {mid_x, first.start.y};
    out_second = {mid_x, second.start.y};
    const int64_t seam = overlap_hi - overlap_lo;
    out_bridge_width = seam > 0 ? static_cast<int32_t>(std::min<int64_t>(seam, std::numeric_limits<int32_t>::max()))
                                : std::max(first.width, second.width);
    return true;
  }
  if (first_v && second_v && first.start.x != second.start.x) {
    const int64_t overlap_lo = std::max<int64_t>(std::min(first.start.y, first.end.y), std::min(second.start.y, second.end.y));
    const int64_t overlap_hi = std::min<int64_t>(std::max(first.start.y, first.end.y), std::max(second.start.y, second.end.y));
    if (overlap_lo > overlap_hi) {
      return false;
    }
    const int64_t f_lo_x = static_cast<int64_t>(first.start.x) - first.width / 2;
    const int64_t f_hi_x = static_cast<int64_t>(first.start.x) + (static_cast<int64_t>(first.width) + 1) / 2;
    const int64_t s_lo_x = static_cast<int64_t>(second.start.x) - second.width / 2;
    const int64_t s_hi_x = static_cast<int64_t>(second.start.x) + (static_cast<int64_t>(second.width) + 1) / 2;
    if (f_hi_x < s_lo_x || s_hi_x < f_lo_x) {
      return false;
    }
    const int32_t mid_y = static_cast<int32_t>((overlap_lo + overlap_hi) / 2);
    out_first = {first.start.x, mid_y};
    out_second = {second.start.x, mid_y};
    const int64_t seam = overlap_hi - overlap_lo;
    out_bridge_width = seam > 0 ? static_cast<int32_t>(std::min<int64_t>(seam, std::numeric_limits<int32_t>::max()))
                                : std::max(first.width, second.width);
    return true;
  }
  return false;
}

bool wireIntersectionPoint(const WireSegment& first, const WireSegment& second, Point& out)
{
  const bool first_h = first.start.y == first.end.y;
  const bool first_v = first.start.x == first.end.x;
  const bool second_h = second.start.y == second.end.y;
  const bool second_v = second.start.x == second.end.x;
  if (!((first_h || first_v) && (second_h || second_v))) {
    throw std::runtime_error("The power wire segment is oblique!");
  }
  if (first_h && second_v) {
    out = {second.start.x, first.start.y};
  } else if (first_v && second_h) {
    out = {first.start.x, second.start.y};
  } else {
    return false;
  }
  const int32_t f_min_x = std::min(first.start.x, first.end.x);
  const int32_t f_max_x = std::max(first.start.x, first.end.x);
  const int32_t f_min_y = std::min(first.start.y, first.end.y);
  const int32_t f_max_y = std::max(first.start.y, first.end.y);
  const int32_t s_min_x = std::min(second.start.x, second.end.x);
  const int32_t s_max_x = std::max(second.start.x, second.end.x);
  const int32_t s_min_y = std::min(second.start.y, second.end.y);
  const int32_t s_max_y = std::max(second.start.y, second.end.y);
  return f_min_x <= out.x && out.x <= f_max_x && f_min_y <= out.y && out.y <= f_max_y
         && s_min_x <= out.x && out.x <= s_max_x && s_min_y <= out.y && out.y <= s_max_y;
}

bool projectPointToWireSegment(const WireSegment& segment, Point pt, Point& out)
{
  const double first_x = segment.start.x;
  const double first_y = segment.start.y;
  const double dx = static_cast<double>(segment.end.x) - first_x;
  const double dy = static_cast<double>(segment.end.y) - first_y;
  const double length_squared = dx * dx + dy * dy;
  if (length_squared <= 0.0) {
    return false;
  }
  const double projection = std::clamp(((pt.x - first_x) * dx + (pt.y - first_y) * dy) / length_squared, 0.0, 1.0);
  const double projected_x = first_x + projection * dx;
  const double projected_y = first_y + projection * dy;
  const double dist_sq = (pt.x - projected_x) * (pt.x - projected_x) + (pt.y - projected_y) * (pt.y - projected_y);
  const double half_width = static_cast<double>(segment.width) / 2.0;
  if (dist_sq > half_width * half_width) {
    return false;
  }
  out = {static_cast<int32_t>(std::llround(projected_x)), static_cast<int32_t>(std::llround(projected_y))};
  return true;
}

bool pinWireConnectionPoint(const WireSegment& segment, const PinShape& pin, Point& out)
{
  const int64_t half_width = segment.width / 2;
  const int64_t min_x = std::min(segment.start.x, segment.end.x);
  const int64_t max_x = std::max(segment.start.x, segment.end.x);
  const int64_t min_y = std::min(segment.start.y, segment.end.y);
  const int64_t max_y = std::max(segment.start.y, segment.end.y);
  const bool is_horizontal = segment.start.y == segment.end.y;
  const bool is_vertical = segment.start.x == segment.end.x;
  if (!(is_horizontal || is_vertical)) {
    throw std::runtime_error("The power wire segment is oblique!");
  }

  const int64_t wire_low_x = is_horizontal ? min_x : static_cast<int64_t>(segment.start.x) - half_width;
  const int64_t wire_high_x = is_horizontal ? max_x : static_cast<int64_t>(segment.start.x) + half_width;
  const int64_t wire_low_y = is_vertical ? min_y : static_cast<int64_t>(segment.start.y) - half_width;
  const int64_t wire_high_y = is_vertical ? max_y : static_cast<int64_t>(segment.start.y) + half_width;
  const bool has_overlap = pin.box.low_x <= wire_high_x && wire_low_x <= pin.box.high_x
                           && pin.box.low_y <= wire_high_y && wire_low_y <= pin.box.high_y;
  if (!has_overlap) {
    return false;
  }

  if (is_horizontal) {
    const int32_t overlap_low_x = std::max(pin.box.low_x, static_cast<int32_t>(min_x));
    const int32_t overlap_high_x = std::min(pin.box.high_x, static_cast<int32_t>(max_x));
    out = {std::clamp(pin.center.x, overlap_low_x, overlap_high_x), segment.start.y};
  } else {
    const int32_t overlap_low_y = std::max(pin.box.low_y, static_cast<int32_t>(min_y));
    const int32_t overlap_high_y = std::min(pin.box.high_y, static_cast<int32_t>(max_y));
    out = {segment.start.x, std::clamp(pin.center.y, overlap_low_y, overlap_high_y)};
  }
  return true;
}

bool pinViaLandingOverlaps(const PhysicalVia& via, int32_t layer_id, const PinShape& pin)
{
  std::vector<Box64> boxes;
  auto matchesSide = [&](bool top_side) {
    collectViaLandingBoxes(via, top_side, boxes);
    for (const Box64& box : boxes) {
      if (box.overlaps(pin.box.low_x, pin.box.low_y, pin.box.high_x, pin.box.high_y)) {
        return true;
      }
    }
    return false;
  };
  if (via.bottom_layer_id == layer_id && matchesSide(false)) {
    return true;
  }
  if (via.top_layer_id == layer_id && matchesSide(true)) {
    return true;
  }
  return false;
}

void addWireEndpointAndIntersectionNodes(const PhysicalNet& phys_net, const WireSpatialIndex& index, NetGrid& net_grid,
                                         NetBuildScratch& scratch)
{
  const auto& wires = phys_net.wires;
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto& seg = wires[i];
    const std::size_t n0 = getOrCreateNode(net_grid, scratch, seg.layer_id, seg.start, false);
    const std::size_t n1 = getOrCreateNode(net_grid, scratch, seg.layer_id, seg.end, false);
    appendSegmentNode(scratch, i, n0);
    appendSegmentNode(scratch, i, n1);
  }

  // Every segment node stays strictly on its own wire centerline so off-center
  // width-touching stubs never detour longitudinal wire resistance.
  auto tryAttachShared = [&](std::size_t i, std::size_t j, Point pt) {
    if (!isPointOnWireSegment(wires[i], pt) || !isPointOnWireSegment(wires[j], pt)) {
      return;
    }
    const Point pi = projectOntoWireCenterline(wires[i], pt);
    const Point pj = projectOntoWireCenterline(wires[j], pt);
    const std::size_t ni = getOrCreateNode(net_grid, scratch, wires[i].layer_id, pi, false);
    appendSegmentNode(scratch, i, ni);
    if (pi == pj) {
      appendSegmentNode(scratch, j, ni);
      return;
    }
    const std::size_t nj = getOrCreateNode(net_grid, scratch, wires[j].layer_id, pj, false);
    appendSegmentNode(scratch, j, nj);
    scratch.transverse_bridges.push_back(TransverseBridge{
        ni,
        nj,
        wires[i].layer_id,
        wires[i].layer_name,
        std::max(wires[i].width, wires[j].width),
    });
  };

  std::vector<std::size_t> candidates;
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const Box64 box = conservativeSegmentBox(wires[i]);
    index.queryBox(wires[i].layer_id, box.min_x, box.min_y, box.max_x, box.max_y, candidates);
    for (std::size_t j : candidates) {
      if (j <= i) {
        continue;
      }
      tryAttachShared(i, j, wires[i].start);
      tryAttachShared(i, j, wires[i].end);
      tryAttachShared(i, j, wires[j].start);
      tryAttachShared(i, j, wires[j].end);
      Point cross;
      if (wireIntersectionPoint(wires[i], wires[j], cross)) {
        tryAttachShared(i, j, cross);
      }
      Point pi_abut;
      Point pj_abut;
      int32_t abut_width = 0;
      if (parallelWireAbutmentBridge(wires[i], wires[j], pi_abut, pj_abut, abut_width)) {
        const std::size_t ni = getOrCreateNode(net_grid, scratch, wires[i].layer_id, pi_abut, false);
        const std::size_t nj = getOrCreateNode(net_grid, scratch, wires[j].layer_id, pj_abut, false);
        appendSegmentNode(scratch, i, ni);
        appendSegmentNode(scratch, j, nj);
        if (ni != nj) {
          scratch.transverse_bridges.push_back(TransverseBridge{
              ni,
              nj,
              wires[i].layer_id,
              wires[i].layer_name,
              abut_width,
          });
        }
      }
    }
  }
}

}  // namespace iemir::detail

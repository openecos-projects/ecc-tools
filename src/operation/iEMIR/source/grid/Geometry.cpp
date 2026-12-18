// SPDX-License-Identifier: MulanPSL-2.0
#include "GridBuilder.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace iemir::detail {

bool isPointOnWireSegment(const WireSegment& segment, Point pt)
{
  const int32_t half_width = segment.width / 2;
  const int32_t min_x = std::min(segment.start.x, segment.end.x);
  const int32_t max_x = std::max(segment.start.x, segment.end.x);
  const int32_t min_y = std::min(segment.start.y, segment.end.y);
  const int32_t max_y = std::max(segment.start.y, segment.end.y);
  if (segment.start.y == segment.end.y) {
    return min_x <= pt.x && pt.x <= max_x && std::abs(pt.y - segment.start.y) <= half_width;
  }
  if (segment.start.x == segment.end.x) {
    return min_y <= pt.y && pt.y <= max_y && std::abs(pt.x - segment.start.x) <= half_width;
  }
  throw std::runtime_error("The power wire segment is oblique!");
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
  const int32_t half_width = segment.width / 2;
  const int32_t min_x = std::min(segment.start.x, segment.end.x);
  const int32_t max_x = std::max(segment.start.x, segment.end.x);
  const int32_t min_y = std::min(segment.start.y, segment.end.y);
  const int32_t max_y = std::max(segment.start.y, segment.end.y);
  const bool is_horizontal = segment.start.y == segment.end.y;
  const bool is_vertical = segment.start.x == segment.end.x;
  if (!(is_horizontal || is_vertical)) {
    throw std::runtime_error("The power wire segment is oblique!");
  }

  const int32_t wire_low_x = is_horizontal ? min_x : segment.start.x - half_width;
  const int32_t wire_high_x = is_horizontal ? max_x : segment.start.x + half_width;
  const int32_t wire_low_y = is_vertical ? min_y : segment.start.y - half_width;
  const int32_t wire_high_y = is_vertical ? max_y : segment.start.y + half_width;
  const bool has_overlap = pin.box.low_x <= wire_high_x && wire_low_x <= pin.box.high_x
                           && pin.box.low_y <= wire_high_y && wire_low_y <= pin.box.high_y;
  if (!has_overlap) {
    return false;
  }

  if (is_horizontal) {
    const int32_t overlap_low_x = std::max(pin.box.low_x, min_x);
    const int32_t overlap_high_x = std::min(pin.box.high_x, max_x);
    out = {std::clamp(pin.center.x, overlap_low_x, overlap_high_x), segment.start.y};
  } else {
    const int32_t overlap_low_y = std::max(pin.box.low_y, min_y);
    const int32_t overlap_high_y = std::min(pin.box.high_y, max_y);
    out = {segment.start.x, std::clamp(pin.center.y, overlap_low_y, overlap_high_y)};
  }
  return true;
}

void addWireEndpointAndIntersectionNodes(const PhysicalNet& phys_net, NetGrid& net_grid, NetBuildScratch& scratch)
{
  const auto& wires = phys_net.wires;
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto& seg = wires[i];
    if (seg.start.x != seg.end.x && seg.start.y != seg.end.y) {
      throw std::runtime_error("The power wire segment is oblique!");
    }
    const std::size_t n0 = getOrCreateNode(net_grid, scratch, seg.layer_id, seg.start, false);
    const std::size_t n1 = getOrCreateNode(net_grid, scratch, seg.layer_id, seg.end, false);
    appendSegmentNode(scratch, i, n0);
    appendSegmentNode(scratch, i, n1);
  }

  auto tryAttachShared = [&](std::size_t i, std::size_t j, Point pt) {
    if (!isPointOnWireSegment(wires[i], pt) || !isPointOnWireSegment(wires[j], pt)) {
      return;
    }
    const std::size_t node_id = getOrCreateNode(net_grid, scratch, wires[i].layer_id, pt, false);
    appendSegmentNode(scratch, i, node_id);
    appendSegmentNode(scratch, j, node_id);
  };

  for (std::size_t i = 0; i < wires.size(); ++i) {
    for (std::size_t j = i + 1; j < wires.size(); ++j) {
      if (wires[i].layer_id != wires[j].layer_id) {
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
    }
  }
}

}  // namespace iemir::detail

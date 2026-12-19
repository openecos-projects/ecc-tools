// SPDX-License-Identifier: MulanPSL-2.0
#include "GridBuilder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace iemir::detail {
namespace {

struct Box64
{
  int64_t min_x = std::numeric_limits<int64_t>::max();
  int64_t min_y = std::numeric_limits<int64_t>::max();
  int64_t max_x = std::numeric_limits<int64_t>::min();
  int64_t max_y = std::numeric_limits<int64_t>::min();

  void expand(const Box64& other)
  {
    min_x = std::min(min_x, other.min_x);
    min_y = std::min(min_y, other.min_y);
    max_x = std::max(max_x, other.max_x);
    max_y = std::max(max_y, other.max_y);
  }

  bool overlaps(int64_t qmin_x, int64_t qmin_y, int64_t qmax_x, int64_t qmax_y) const
  {
    return min_x <= qmax_x && qmin_x <= max_x && min_y <= qmax_y && qmin_y <= max_y;
  }
};

// Conservative 64-bit width-inflated AABB that contains every point or box
// accepted by isPointOnWireSegment, wireIntersectionPoint, pinWireConnectionPoint,
// and clamped endpoint projection in projectPointToWireSegment.
Box64 conservativeSegmentBox(const WireSegment& seg)
{
  const int64_t hw = std::max<int64_t>(0, (static_cast<int64_t>(seg.width) + 1) / 2);
  const int64_t x0 = std::min<int64_t>(seg.start.x, seg.end.x);
  const int64_t x1 = std::max<int64_t>(seg.start.x, seg.end.x);
  const int64_t y0 = std::min<int64_t>(seg.start.y, seg.end.y);
  const int64_t y1 = std::max<int64_t>(seg.start.y, seg.end.y);
  return Box64{x0 - hw, y0 - hw, x1 + hw, y1 + hw};
}

Box64 viaLandingBox(Point location, const Rect& rel_box)
{
  const int64_t rel_lo_x = std::min(rel_box.low_x, rel_box.high_x);
  const int64_t rel_hi_x = std::max(rel_box.low_x, rel_box.high_x);
  const int64_t rel_lo_y = std::min(rel_box.low_y, rel_box.high_y);
  const int64_t rel_hi_y = std::max(rel_box.low_y, rel_box.high_y);
  return Box64{
      static_cast<int64_t>(location.x) + rel_lo_x,
      static_cast<int64_t>(location.y) + rel_lo_y,
      static_cast<int64_t>(location.x) + rel_hi_x,
      static_cast<int64_t>(location.y) + rel_hi_y,
  };
}

struct BvhNode
{
  Box64 bounds;
  std::size_t left = 0;   // Internal: left child index. Leaf: start offset in items.
  std::size_t right = 0;  // Internal: right child index. Leaf: item count.
  bool is_leaf = false;
};

struct LayerBvh
{
  static constexpr std::size_t kMaxLeafItems = 12;

  struct Item
  {
    std::size_t segment_idx = 0;
    Box64 box;
    int64_t cx = 0;
    int64_t cy = 0;
  };

  std::vector<Item> items;
  std::vector<BvhNode> nodes;

  void build()
  {
    if (items.empty()) {
      return;
    }
    nodes.reserve(2 * items.size() / kMaxLeafItems + 4);
    buildRange(0, items.size());
  }

  std::size_t buildRange(std::size_t begin, std::size_t end)
  {
    const std::size_t node_idx = nodes.size();
    nodes.emplace_back();

    Box64 bounds;
    Box64 centroid_bounds;
    for (std::size_t i = begin; i < end; ++i) {
      bounds.expand(items[i].box);
      centroid_bounds.min_x = std::min(centroid_bounds.min_x, items[i].cx);
      centroid_bounds.max_x = std::max(centroid_bounds.max_x, items[i].cx);
      centroid_bounds.min_y = std::min(centroid_bounds.min_y, items[i].cy);
      centroid_bounds.max_y = std::max(centroid_bounds.max_y, items[i].cy);
    }

    const std::size_t count = end - begin;
    if (count <= kMaxLeafItems) {
      nodes[node_idx] = BvhNode{bounds, begin, count, true};
      return node_idx;
    }

    const int64_t span_x = centroid_bounds.max_x - centroid_bounds.min_x;
    const int64_t span_y = centroid_bounds.max_y - centroid_bounds.min_y;
    const bool split_x = span_x >= span_y;
    const std::size_t mid = begin + count / 2;

    std::nth_element(items.begin() + static_cast<std::ptrdiff_t>(begin),
                     items.begin() + static_cast<std::ptrdiff_t>(mid),
                     items.begin() + static_cast<std::ptrdiff_t>(end),
                     [split_x](const Item& a, const Item& b) {
                       if (split_x) {
                         if (a.cx != b.cx) return a.cx < b.cx;
                         if (a.cy != b.cy) return a.cy < b.cy;
                       } else {
                         if (a.cy != b.cy) return a.cy < b.cy;
                         if (a.cx != b.cx) return a.cx < b.cx;
                       }
                       return a.segment_idx < b.segment_idx;
                     });

    const std::size_t left_child = buildRange(begin, mid);
    const std::size_t right_child = buildRange(mid, end);
    nodes[node_idx] = BvhNode{bounds, left_child, right_child, false};
    return node_idx;
  }

  void query(int64_t qmin_x, int64_t qmin_y, int64_t qmax_x, int64_t qmax_y,
             std::vector<std::size_t>& out_indices) const
  {
    if (nodes.empty() || !nodes[0].bounds.overlaps(qmin_x, qmin_y, qmax_x, qmax_y)) {
      return;
    }
    std::vector<std::size_t> stack;
    stack.reserve(64);
    stack.push_back(0);
    while (!stack.empty()) {
      const auto& node = nodes[stack.back()];
      stack.pop_back();
      if (node.is_leaf) {
        const std::size_t end = node.left + node.right;
        for (std::size_t i = node.left; i < end; ++i) {
          if (items[i].box.overlaps(qmin_x, qmin_y, qmax_x, qmax_y)) {
            out_indices.push_back(items[i].segment_idx);
          }
        }
      } else {
        if (nodes[node.right].bounds.overlaps(qmin_x, qmin_y, qmax_x, qmax_y)) {
          stack.push_back(node.right);
        }
        if (nodes[node.left].bounds.overlaps(qmin_x, qmin_y, qmax_x, qmax_y)) {
          stack.push_back(node.left);
        }
      }
    }
  }
};

}  // namespace

struct WireSpatialIndex::Impl
{
  std::unordered_map<int32_t, LayerBvh> by_layer_id;
  std::unordered_map<std::string, std::vector<int32_t>> name_to_layer_ids;
};

WireSpatialIndex::WireSpatialIndex(const std::vector<WireSegment>& wires) : _impl(std::make_unique<Impl>())
{
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto& seg = wires[i];
    if (seg.start.x != seg.end.x && seg.start.y != seg.end.y) {
      throw std::runtime_error("The power wire segment is oblique!");
    }
    const Box64 box = conservativeSegmentBox(seg);
    const int64_t cx = static_cast<int64_t>(seg.start.x) + static_cast<int64_t>(seg.end.x);
    const int64_t cy = static_cast<int64_t>(seg.start.y) + static_cast<int64_t>(seg.end.y);
    _impl->by_layer_id[seg.layer_id].items.push_back(LayerBvh::Item{i, box, cx, cy});
    auto& ids = _impl->name_to_layer_ids[seg.layer_name];
    if (std::find(ids.begin(), ids.end(), seg.layer_id) == ids.end()) {
      ids.push_back(seg.layer_id);
    }
  }
  for (auto& [layer_id, bvh] : _impl->by_layer_id) {
    bvh.build();
  }
}

WireSpatialIndex::~WireSpatialIndex() = default;

void WireSpatialIndex::queryBox(int32_t layer_id, int64_t min_x, int64_t min_y, int64_t max_x, int64_t max_y,
                                std::vector<std::size_t>& out_indices) const
{
  out_indices.clear();
  const auto it = _impl->by_layer_id.find(layer_id);
  if (it == _impl->by_layer_id.end()) {
    return;
  }
  it->second.query(min_x, min_y, max_x, max_y, out_indices);
  std::sort(out_indices.begin(), out_indices.end());
}

void WireSpatialIndex::queryPoint(int32_t layer_id, Point pt, std::vector<std::size_t>& out_indices) const
{
  queryBox(layer_id, pt.x, pt.y, pt.x, pt.y, out_indices);
}

void WireSpatialIndex::queryLayerNamePoint(const std::string& layer_name, Point pt,
                                           std::vector<std::size_t>& out_indices) const
{
  out_indices.clear();
  const auto name_it = _impl->name_to_layer_ids.find(layer_name);
  if (name_it == _impl->name_to_layer_ids.end()) {
    return;
  }
  for (int32_t layer_id : name_it->second) {
    if (const auto it = _impl->by_layer_id.find(layer_id); it != _impl->by_layer_id.end()) {
      it->second.query(pt.x, pt.y, pt.x, pt.y, out_indices);
    }
  }
  std::sort(out_indices.begin(), out_indices.end());
}

struct ViaSpatialIndex::Impl
{
  std::unordered_map<int32_t, LayerBvh> by_layer_id;
};

ViaSpatialIndex::ViaSpatialIndex(const std::vector<PhysicalVia>& vias) : _impl(std::make_unique<Impl>())
{
  auto addLanding = [&](int32_t layer_id, std::size_t via_idx, const Box64& box) {
    const int64_t cx = box.min_x + box.max_x;
    const int64_t cy = box.min_y + box.max_y;
    _impl->by_layer_id[layer_id].items.push_back(LayerBvh::Item{via_idx, box, cx, cy});
  };
  auto indexSide = [&](int32_t layer_id, std::size_t via_idx, const PhysicalVia& via, const std::vector<Rect>& boxes) {
    if (!boxes.empty()) {
      for (const Rect& rel_box : boxes) {
        addLanding(layer_id, via_idx, viaLandingBox(via.location, rel_box));
      }
    } else if (!via.has_explicit_landing_geometry) {
      addLanding(layer_id, via_idx, viaLandingBox(via.location, Rect{}));
    }
  };
  for (std::size_t i = 0; i < vias.size(); ++i) {
    const auto& via = vias[i];
    indexSide(via.bottom_layer_id, i, via, via.bottom_boxes);
    indexSide(via.top_layer_id, i, via, via.top_boxes);
  }
  for (auto& [layer_id, bvh] : _impl->by_layer_id) {
    bvh.build();
  }
}

ViaSpatialIndex::~ViaSpatialIndex() = default;

void ViaSpatialIndex::queryBox(int32_t layer_id, int64_t min_x, int64_t min_y, int64_t max_x, int64_t max_y,
                               std::vector<std::size_t>& out_indices) const
{
  out_indices.clear();
  const auto it = _impl->by_layer_id.find(layer_id);
  if (it == _impl->by_layer_id.end()) {
    return;
  }
  it->second.query(min_x, min_y, max_x, max_y, out_indices);
  std::sort(out_indices.begin(), out_indices.end());
  out_indices.erase(std::unique(out_indices.begin(), out_indices.end()), out_indices.end());
}

bool isPointOnWireSegment(const WireSegment& segment, Point pt)
{
  const int64_t half_width = segment.width / 2;
  const int64_t min_x = std::min(segment.start.x, segment.end.x);
  const int64_t max_x = std::max(segment.start.x, segment.end.x);
  const int64_t min_y = std::min(segment.start.y, segment.end.y);
  const int64_t max_y = std::max(segment.start.y, segment.end.y);
  if (segment.start.y == segment.end.y) {
    return min_x <= pt.x && pt.x <= max_x && std::abs(static_cast<int64_t>(pt.y) - segment.start.y) <= half_width;
  }
  if (segment.start.x == segment.end.x) {
    return min_y <= pt.y && pt.y <= max_y && std::abs(static_cast<int64_t>(pt.x) - segment.start.x) <= half_width;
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
  auto matchesSide = [&](const std::vector<Rect>& boxes) {
    if (!boxes.empty()) {
      for (const Rect& rel_box : boxes) {
        const Box64 box = viaLandingBox(via.location, rel_box);
        if (box.overlaps(pin.box.low_x, pin.box.low_y, pin.box.high_x, pin.box.high_y)) {
          return true;
        }
      }
      return false;
    }
    if (via.has_explicit_landing_geometry) {
      return false;
    }
    const Box64 box = viaLandingBox(via.location, Rect{});
    return box.overlaps(pin.box.low_x, pin.box.low_y, pin.box.high_x, pin.box.high_y);
  };
  if (via.bottom_layer_id == layer_id && matchesSide(via.bottom_boxes)) {
    return true;
  }
  if (via.top_layer_id == layer_id && matchesSide(via.top_boxes)) {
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

  auto tryAttachShared = [&](std::size_t i, std::size_t j, Point pt) {
    if (!isPointOnWireSegment(wires[i], pt) || !isPointOnWireSegment(wires[j], pt)) {
      return;
    }
    const std::size_t node_id = getOrCreateNode(net_grid, scratch, wires[i].layer_id, pt, false);
    appendSegmentNode(scratch, i, node_id);
    appendSegmentNode(scratch, j, node_id);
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
    }
  }
}

}  // namespace iemir::detail

// SPDX-License-Identifier: MulanPSL-2.0
#include "GridBuilderInternal.hpp"

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace iemir::detail {
namespace {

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
    std::size_t index = 0;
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
                       return a.index < b.index;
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
            out_indices.push_back(items[i].index);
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

void collectViaLandingBoxes(const PhysicalVia& via, bool top_side, std::vector<Box64>& out_boxes)
{
  out_boxes.clear();
  const auto& rel_boxes = top_side ? via.top_boxes : via.bottom_boxes;
  if (!rel_boxes.empty()) {
    out_boxes.reserve(rel_boxes.size());
    for (const Rect& rel_box : rel_boxes) {
      out_boxes.push_back(viaLandingBox(via.location, rel_box));
    }
    return;
  }
  if (!via.has_explicit_landing_geometry) {
    out_boxes.push_back(viaLandingBox(via.location, Rect{}));
  }
}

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
  std::vector<Box64> boxes;
  auto indexSide = [&](int32_t layer_id, std::size_t via_idx, const PhysicalVia& via, bool top_side) {
    collectViaLandingBoxes(via, top_side, boxes);
    for (const Box64& box : boxes) {
      const int64_t cx = box.min_x + box.max_x;
      const int64_t cy = box.min_y + box.max_y;
      _impl->by_layer_id[layer_id].items.push_back(LayerBvh::Item{via_idx, box, cx, cy});
    }
  };
  for (std::size_t i = 0; i < vias.size(); ++i) {
    const auto& via = vias[i];
    indexSide(via.bottom_layer_id, i, via, false);
    indexSide(via.top_layer_id, i, via, true);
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

}  // namespace iemir::detail

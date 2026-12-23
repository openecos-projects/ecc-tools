// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "GridBuilder.hpp"

namespace iemir::detail {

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

struct NodeCoordKey
{
  int32_t layer_id = 0;
  int32_t x = 0;
  int32_t y = 0;
  bool operator==(const NodeCoordKey&) const = default;
};

struct NodeCoordHash
{
  std::size_t operator()(const NodeCoordKey& key) const noexcept
  {
    std::size_t h = std::hash<int32_t>{}(key.layer_id);
    h ^= std::hash<int32_t>{}(key.x) + 0x9e3779b97f4a7c15ULL + (h << 6U) + (h >> 2U);
    h ^= std::hash<int32_t>{}(key.y) + 0x9e3779b97f4a7c15ULL + (h << 6U) + (h >> 2U);
    return h;
  }
};

struct TransverseBridge
{
  std::size_t first_node = 0;
  std::size_t second_node = 0;
  int32_t layer_id = -1;
  std::string layer_name;
  int32_t width = 0;
};

struct NetBuildScratch
{
  std::unordered_map<NodeCoordKey, std::size_t, NodeCoordHash> coord_to_node;
  std::vector<std::vector<std::size_t>> segment_nodes;
  // Longitudinal intervals [lo, hi] along each wire's major axis covered by same-net GDS metal
  // (suppresses duplicate parallel DEF sheet resistance over already-extracted GDS regions).
  std::vector<std::vector<std::pair<int32_t, int32_t>>> gds_covered_intervals;
  std::vector<std::size_t> via_bottom_nodes;
  std::vector<std::size_t> via_top_nodes;
  std::vector<TransverseBridge> transverse_bridges;
  std::unordered_set<std::size_t> source_node_set;

  NetBuildScratch(std::size_t wire_count, std::size_t via_count)
      : segment_nodes(wire_count),
        gds_covered_intervals(wire_count),
        via_bottom_nodes(via_count, 0),
        via_top_nodes(via_count, 0)
  {
  }
};

// Pure-STL per-layer 64-bit width-aware 2D BVH index over orthogonal wire segments.
class WireSpatialIndex
{
 public:
  explicit WireSpatialIndex(const std::vector<WireSegment>& wires);
  ~WireSpatialIndex();

  WireSpatialIndex(const WireSpatialIndex&) = delete;
  WireSpatialIndex& operator=(const WireSpatialIndex&) = delete;

  void queryBox(int32_t layer_id, int64_t min_x, int64_t min_y, int64_t max_x, int64_t max_y,
                std::vector<std::size_t>& out_indices) const;
  void queryPoint(int32_t layer_id, Point pt, std::vector<std::size_t>& out_indices) const;
  void queryLayerNamePoint(const std::string& layer_name, Point pt, std::vector<std::size_t>& out_indices) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> _impl;
};

// Pure-STL per-layer 64-bit 2D BVH index over via landing metal enclosures.
class ViaSpatialIndex
{
 public:
  explicit ViaSpatialIndex(const std::vector<PhysicalVia>& vias);
  ~ViaSpatialIndex();

  ViaSpatialIndex(const ViaSpatialIndex&) = delete;
  ViaSpatialIndex& operator=(const ViaSpatialIndex&) = delete;

  void queryBox(int32_t layer_id, int64_t min_x, int64_t min_y, int64_t max_x, int64_t max_y,
                std::vector<std::size_t>& out_indices) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> _impl;
};

Box64 conservativeSegmentBox(const WireSegment& seg);
Box64 viaLandingBox(Point location, const Rect& rel_box);
// Single source of truth for via landing rectangles shared by ViaSpatialIndex and pinViaLandingOverlaps.
void collectViaLandingBoxes(const PhysicalVia& via, bool top_side, std::vector<Box64>& out_boxes);

std::size_t getOrCreateNode(NetGrid& net_grid, NetBuildScratch& scratch, int32_t layer_id, Point pt, bool is_source);
void appendSegmentNode(NetBuildScratch& scratch, std::size_t segment_idx, std::size_t node_id);
void markSourceNodeId(NetGrid& net_grid, NetBuildScratch& scratch, std::size_t node_id);

Point projectOntoWireCenterline(const WireSegment& segment, Point pt);
bool isPointOnWireSegment(const WireSegment& segment, Point pt);
bool wireIntersectionPoint(const WireSegment& first, const WireSegment& second, Point& out);
bool projectPointToWireSegment(const WireSegment& segment, Point pt, Point& out);
bool pinWireConnectionPoint(const WireSegment& segment, const PinShape& pin, Point& out);
bool pinViaLandingOverlaps(const PhysicalVia& via, int32_t layer_id, const PinShape& pin);
void addWireEndpointAndIntersectionNodes(const PhysicalNet& phys_net, const WireSpatialIndex& index, NetGrid& net_grid,
                                         NetBuildScratch& scratch);

void attachViaNodes(const PhysicalNet& phys_net, const WireSpatialIndex& index, NetGrid& net_grid,
                    NetBuildScratch& scratch);
void attachConfiguredSources(const PhysicalNet& phys_net, const WireSpatialIndex& index,
                             const std::vector<PowerSource>& sources, NetGrid& net_grid, NetBuildScratch& scratch,
                             std::vector<SourceContactRecord>& records);
void attachPinNodes(const PhysicalNet& phys_net, const WireSpatialIndex& wire_index, const ViaSpatialIndex& via_index,
                    NetGrid& net_grid, NetBuildScratch& scratch);

}  // namespace iemir::detail

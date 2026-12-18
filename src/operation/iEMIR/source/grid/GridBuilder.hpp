// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Design.hpp"
#include "PowerGrid.hpp"
#include "PowerSources.hpp"
#include "Technology.hpp"

namespace iemir {

PowerGrid buildPowerGrid(const Design& design, const Technology& technology, const std::vector<PowerSource>& sources,
                         double temperature_c);

void connectDeviceLayerPins(const PhysicalNet& phys_net, NetGrid& net_grid);

namespace detail {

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

struct NetBuildScratch
{
  std::unordered_map<NodeCoordKey, std::size_t, NodeCoordHash> coord_to_node;
  std::vector<std::vector<std::size_t>> segment_nodes;
  std::unordered_set<std::size_t> source_node_set;

  explicit NetBuildScratch(std::size_t wire_count) : segment_nodes(wire_count) {}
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

std::size_t getOrCreateNode(NetGrid& net_grid, NetBuildScratch& scratch, int32_t layer_id, Point pt, bool is_source);
void appendSegmentNode(NetBuildScratch& scratch, std::size_t segment_idx, std::size_t node_id);
void markSourceNodeId(NetGrid& net_grid, NetBuildScratch& scratch, std::size_t node_id);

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

}  // namespace detail
}  // namespace iemir

// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <tuple>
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

struct NetBuildScratch
{
  std::map<std::tuple<int32_t, int32_t, int32_t>, std::size_t> coord_to_node;
  std::map<std::size_t, std::vector<std::size_t>> segment_nodes;
};

std::size_t getOrCreateNode(NetGrid& net_grid, NetBuildScratch& scratch, int32_t layer_id, Point pt, bool is_source);
void appendSegmentNode(NetBuildScratch& scratch, std::size_t segment_idx, std::size_t node_id);

bool isPointOnWireSegment(const WireSegment& segment, Point pt);
bool wireIntersectionPoint(const WireSegment& first, const WireSegment& second, Point& out);
bool projectPointToWireSegment(const WireSegment& segment, Point pt, Point& out);
bool pinWireConnectionPoint(const WireSegment& segment, const PinShape& pin, Point& out);
void addWireEndpointAndIntersectionNodes(const PhysicalNet& phys_net, NetGrid& net_grid, NetBuildScratch& scratch);

void attachViaNodes(const PhysicalNet& phys_net, NetGrid& net_grid, NetBuildScratch& scratch);
void attachConfiguredSources(const PhysicalNet& phys_net, const std::vector<PowerSource>& sources, NetGrid& net_grid,
                             NetBuildScratch& scratch, std::vector<SourceContactRecord>& records);
void attachPinNodes(const PhysicalNet& phys_net, NetGrid& net_grid, NetBuildScratch& scratch);

}  // namespace detail
}  // namespace iemir

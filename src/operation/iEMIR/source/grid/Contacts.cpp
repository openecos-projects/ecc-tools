// SPDX-License-Identifier: MulanPSL-2.0
#include "GridBuilder.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>

namespace iemir {

void connectDeviceLayerPins(const PhysicalNet& phys_net, NetGrid& net_grid)
{
  for (const auto& [key, has_geometry] : phys_net.pin_has_geometry) {
    if (has_geometry) {
      continue;  // Never repair a disconnected metal pin by aliasing it.
    }
    const auto contacts = net_grid.instance_nodes.find(key.instance_id);
    if (contacts == net_grid.instance_nodes.end() || contacts->second.empty()) {
      continue;
    }
    // A geometry-free device-layer pin is served through this instance's
    // physical contacts only when DEF explicitly connects both to THIS net.
    net_grid.instance_pin_nodes[key] = contacts->second;
  }
}

namespace detail {

namespace {
void addUnique(std::vector<std::size_t>& list, std::size_t id)
{
  if (std::find(list.begin(), list.end(), id) == list.end()) {
    list.push_back(id);
  }
}
}  // namespace

void attachViaNodes(const PhysicalNet& phys_net, NetGrid& net_grid, NetBuildScratch& scratch)
{
  for (const auto& via : phys_net.vias) {
    const std::size_t bottom_id = getOrCreateNode(net_grid, scratch, via.bottom_layer_id, via.location, false);
    const std::size_t top_id = getOrCreateNode(net_grid, scratch, via.top_layer_id, via.location, false);
    for (std::size_t seg_idx = 0; seg_idx < phys_net.wires.size(); ++seg_idx) {
      const auto& seg = phys_net.wires[seg_idx];
      if (seg.layer_id == via.bottom_layer_id && isPointOnWireSegment(seg, via.location)) {
        appendSegmentNode(scratch, seg_idx, bottom_id);
      }
      if (seg.layer_id == via.top_layer_id && isPointOnWireSegment(seg, via.location)) {
        appendSegmentNode(scratch, seg_idx, top_id);
      }
    }
  }
}

void attachConfiguredSources(const PhysicalNet& phys_net, const std::vector<PowerSource>& sources, NetGrid& net_grid,
                             NetBuildScratch& scratch, std::vector<SourceContactRecord>& records)
{
  for (const auto& source : sources) {
    if (source.net_name != phys_net.name) {
      continue;
    }
    bool connected = false;
    auto markSource = [&](int32_t layer_id, Point snapped, const char* kind, std::size_t element_index) {
      const std::size_t node_id = getOrCreateNode(net_grid, scratch, layer_id, snapped, true);
      addUnique(net_grid.source_node_ids, node_id);
      const double displacement = std::hypot(static_cast<double>(snapped.x) - source.location.x,
                                             static_cast<double>(snapped.y) - source.location.y);
      records.push_back(SourceContactRecord{
          source.name,
          phys_net.name,
          source.layer_name,
          source.location,
          node_id,
          snapped,
          displacement,
          kind,
          element_index,
      });
      connected = true;
      return node_id;
    };

    for (std::size_t via_idx = 0; via_idx < phys_net.vias.size(); ++via_idx) {
      const auto& via = phys_net.vias[via_idx];
      if (via.bottom_layer_name == source.layer_name && via.location == source.location) {
        markSource(via.bottom_layer_id, via.location, "via_bottom", via_idx);
      }
      if (via.top_layer_name == source.layer_name && via.location == source.location) {
        markSource(via.top_layer_id, via.location, "via_top", via_idx);
      }
    }

    struct WireCandidate
    {
      std::size_t segment_idx;
      Point snapped;
      double dist_sq;
    };
    std::vector<WireCandidate> candidates;
    double nearest_dist_sq = connected ? 0.0 : std::numeric_limits<double>::max();
    for (std::size_t seg_idx = 0; seg_idx < phys_net.wires.size(); ++seg_idx) {
      const auto& seg = phys_net.wires[seg_idx];
      Point snapped;
      if (seg.layer_name != source.layer_name || !projectPointToWireSegment(seg, source.location, snapped)) {
        continue;
      }
      const double dx = static_cast<double>(snapped.x) - source.location.x;
      const double dy = static_cast<double>(snapped.y) - source.location.y;
      const double dist_sq = dx * dx + dy * dy;
      nearest_dist_sq = std::min(nearest_dist_sq, dist_sq);
      candidates.push_back({seg_idx, snapped, dist_sq});
    }

    // A PLOC entry is a point contact. Keep all segments at the nearest
    // contact (including a shared endpoint) without creating extra sources.
    for (const auto& candidate : candidates) {
      if (candidate.dist_sq != nearest_dist_sq) {
        continue;
      }
      const auto& seg = phys_net.wires[candidate.segment_idx];
      const std::size_t node_id = markSource(seg.layer_id, candidate.snapped, "wire", candidate.segment_idx);
      appendSegmentNode(scratch, candidate.segment_idx, node_id);
    }

    if (!connected) {
      throw std::runtime_error("PLOC source " + source.name + " is not on routed net " + phys_net.name + " at " + source.layer_name
                               + " (" + std::to_string(source.location.x) + "," + std::to_string(source.location.y) + ") DBU");
    }
  }
}

void attachPinNodes(const PhysicalNet& phys_net, NetGrid& net_grid, NetBuildScratch& scratch)
{
  for (const auto& pin : phys_net.pin_shapes) {
    std::set<std::size_t> pin_nodes;
    for (std::size_t seg_idx = 0; seg_idx < phys_net.wires.size(); ++seg_idx) {
      const auto& seg = phys_net.wires[seg_idx];
      Point contact;
      if (seg.layer_id == pin.layer_id && pinWireConnectionPoint(seg, pin, contact)) {
        const std::size_t node_id = getOrCreateNode(net_grid, scratch, pin.layer_id, contact, pin.is_source);
        appendSegmentNode(scratch, seg_idx, node_id);
        pin_nodes.insert(node_id);
      }
    }
    for (std::size_t node_id : pin_nodes) {
      if (pin.is_source) {
        addUnique(net_grid.source_node_ids, node_id);
        continue;
      }
      addUnique(net_grid.instance_nodes[pin.instance_id], node_id);
      addUnique(net_grid.instance_pin_nodes[PinKey{pin.instance_id, pin.pin_name}], node_id);
    }
  }
  connectDeviceLayerPins(phys_net, net_grid);
}

}  // namespace detail
}  // namespace iemir

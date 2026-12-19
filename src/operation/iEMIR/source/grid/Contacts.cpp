// SPDX-License-Identifier: MulanPSL-2.0
#include "GridBuilder.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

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

struct ViaPointKey
{
  std::string layer_name;
  int32_t x = 0;
  int32_t y = 0;
  bool operator==(const ViaPointKey&) const = default;
};

struct ViaPointHash
{
  std::size_t operator()(const ViaPointKey& key) const noexcept
  {
    std::size_t h = std::hash<std::string>{}(key.layer_name);
    h ^= std::hash<int32_t>{}(key.x) + 0x9e3779b97f4a7c15ULL + (h << 6U) + (h >> 2U);
    h ^= std::hash<int32_t>{}(key.y) + 0x9e3779b97f4a7c15ULL + (h << 6U) + (h >> 2U);
    return h;
  }
};

struct ViaLandingRef
{
  std::size_t via_idx = 0;
  int32_t layer_id = -1;
  const char* kind = nullptr;
};

}  // namespace

void attachViaNodes(const PhysicalNet& phys_net, const WireSpatialIndex& index, NetGrid& net_grid,
                    NetBuildScratch& scratch)
{
  std::vector<std::size_t> candidates;
  for (const auto& via : phys_net.vias) {
    const std::size_t bottom_id = getOrCreateNode(net_grid, scratch, via.bottom_layer_id, via.location, false);
    const std::size_t top_id = getOrCreateNode(net_grid, scratch, via.top_layer_id, via.location, false);

    index.queryPoint(via.bottom_layer_id, via.location, candidates);
    for (std::size_t seg_idx : candidates) {
      if (isPointOnWireSegment(phys_net.wires[seg_idx], via.location)) {
        appendSegmentNode(scratch, seg_idx, bottom_id);
      }
    }

    index.queryPoint(via.top_layer_id, via.location, candidates);
    for (std::size_t seg_idx : candidates) {
      if (isPointOnWireSegment(phys_net.wires[seg_idx], via.location)) {
        appendSegmentNode(scratch, seg_idx, top_id);
      }
    }
  }
}

void attachConfiguredSources(const PhysicalNet& phys_net, const WireSpatialIndex& index,
                             const std::vector<PowerSource>& sources, NetGrid& net_grid, NetBuildScratch& scratch,
                             std::vector<SourceContactRecord>& records)
{
  std::unordered_map<ViaPointKey, std::vector<ViaLandingRef>, ViaPointHash> via_landings;
  bool has_net_source = false;
  for (const auto& source : sources) {
    if (source.net_name == phys_net.name) {
      has_net_source = true;
      break;
    }
  }
  if (!has_net_source) {
    return;
  }

  via_landings.reserve(phys_net.vias.size() * 2);
  for (std::size_t via_idx = 0; via_idx < phys_net.vias.size(); ++via_idx) {
    const auto& via = phys_net.vias[via_idx];
    via_landings[ViaPointKey{via.bottom_layer_name, via.location.x, via.location.y}].push_back(
        ViaLandingRef{via_idx, via.bottom_layer_id, "via_bottom"});
    via_landings[ViaPointKey{via.top_layer_name, via.location.x, via.location.y}].push_back(
        ViaLandingRef{via_idx, via.top_layer_id, "via_top"});
  }

  std::vector<std::size_t> wire_indices;
  for (const auto& source : sources) {
    if (source.net_name != phys_net.name) {
      continue;
    }
    bool connected = false;
    auto markSource = [&](int32_t layer_id, Point snapped, const char* kind, std::size_t element_index) {
      const std::size_t node_id = getOrCreateNode(net_grid, scratch, layer_id, snapped, true);
      markSourceNodeId(net_grid, scratch, node_id);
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

    if (const auto found = via_landings.find(ViaPointKey{source.layer_name, source.location.x, source.location.y});
        found != via_landings.end()) {
      for (const auto& ref : found->second) {
        markSource(ref.layer_id, source.location, ref.kind, ref.via_idx);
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

    index.queryLayerNamePoint(source.layer_name, source.location, wire_indices);
    for (std::size_t seg_idx : wire_indices) {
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

void attachPinNodes(const PhysicalNet& phys_net, const WireSpatialIndex& wire_index, const ViaSpatialIndex& via_index,
                    NetGrid& net_grid, NetBuildScratch& scratch)
{
  constexpr std::size_t kHashSetThreshold = 16;
  std::vector<std::size_t> candidates;
  // Allocate hash sets lazily only for high-fanout pins (e.g. macro PG grids)
  // so 1-contact standard cells pay zero auxiliary memory overhead.
  std::unordered_map<uint64_t, std::unordered_set<std::size_t>> inst_hash;
  std::map<PinKey, std::unordered_set<std::size_t>> pin_hash;

  auto appendUnique = [&](std::vector<std::size_t>& list, auto& hash_map, const auto& key, std::size_t node_id) {
    if (auto it = hash_map.find(key); it != hash_map.end()) {
      if (it->second.insert(node_id).second) {
        list.push_back(node_id);
      }
      return;
    }
    if (std::find(list.begin(), list.end(), node_id) != list.end()) {
      return;
    }
    list.push_back(node_id);
    if (list.size() >= kHashSetThreshold) {
      hash_map.emplace(key, std::unordered_set<std::size_t>(list.begin(), list.end()));
    }
  };

  for (const auto& pin : phys_net.pin_shapes) {
    std::set<std::size_t> pin_nodes;
    wire_index.queryBox(pin.layer_id, pin.box.low_x, pin.box.low_y, pin.box.high_x, pin.box.high_y, candidates);
    for (std::size_t seg_idx : candidates) {
      const auto& seg = phys_net.wires[seg_idx];
      Point contact;
      if (pinWireConnectionPoint(seg, pin, contact)) {
        const std::size_t node_id = getOrCreateNode(net_grid, scratch, pin.layer_id, contact, pin.is_source);
        appendSegmentNode(scratch, seg_idx, node_id);
        pin_nodes.insert(node_id);
      }
    }
    // Per-PinShape wire-first, via-fallback: when a pin rectangle already
    // connects to a same-layer wire (e.g. standard-cell M1 rail), do not also
    // inject current at overlapping via origins (which would skew local drop).
    // Pin rectangles with no same-layer wire (e.g. macro MET4 fingers fed by
    // VIA4 from MET5) attach to all overlapping via landings on that layer.
    if (pin_nodes.empty()) {
      via_index.queryBox(pin.layer_id, pin.box.low_x, pin.box.low_y, pin.box.high_x, pin.box.high_y, candidates);
      for (std::size_t via_idx : candidates) {
        const auto& via = phys_net.vias[via_idx];
        if (pinViaLandingOverlaps(via, pin.layer_id, pin)) {
          const std::size_t node_id = getOrCreateNode(net_grid, scratch, pin.layer_id, via.location, pin.is_source);
          pin_nodes.insert(node_id);
        }
      }
    }
    if (pin_nodes.empty()) {
      continue;
    }
    if (pin.is_source) {
      for (std::size_t node_id : pin_nodes) {
        markSourceNodeId(net_grid, scratch, node_id);
      }
      continue;
    }
    auto& inst_list = net_grid.instance_nodes[pin.instance_id];
    const PinKey key{pin.instance_id, pin.pin_name};
    auto& pin_list = net_grid.instance_pin_nodes[key];
    for (std::size_t node_id : pin_nodes) {
      appendUnique(inst_list, inst_hash, pin.instance_id, node_id);
      appendUnique(pin_list, pin_hash, key, node_id);
    }
  }
  connectDeviceLayerPins(phys_net, net_grid);
}

}  // namespace detail
}  // namespace iemir

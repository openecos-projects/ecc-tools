// SPDX-License-Identifier: MulanPSL-2.0
#include "GridBuilderInternal.hpp"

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
  for (const auto& [key, conn] : phys_net.pin_connections) {
    if (conn.has_non_device_geometry) {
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
  bool is_top = false;
  const char* kind = nullptr;
};

int64_t squaredDistance64(Point a, Point b)
{
  const int64_t dx = static_cast<int64_t>(a.x) - static_cast<int64_t>(b.x);
  const int64_t dy = static_cast<int64_t>(a.y) - static_cast<int64_t>(b.y);
  return dx * dx + dy * dy;
}

}  // namespace

void attachViaNodes(const PhysicalNet& phys_net, const WireSpatialIndex& index, NetGrid& net_grid,
                    NetBuildScratch& scratch)
{
  std::vector<std::size_t> candidates;
  struct Touch
  {
    std::size_t seg_idx = 0;
    Point projected;
    int64_t dist_sq = 0;
  };
  std::vector<Touch> touches;

  auto attachSide = [&](int32_t layer_id, Point via_loc) -> std::size_t {
    index.queryPoint(layer_id, via_loc, candidates);
    touches.clear();
    for (std::size_t seg_idx : candidates) {
      const auto& seg = phys_net.wires[seg_idx];
      if (!isPointOnWireSegment(seg, via_loc)) {
        continue;
      }
      const Point proj = projectOntoWireCenterline(seg, via_loc);
      touches.push_back(Touch{seg_idx, proj, squaredDistance64(via_loc, proj)});
    }
    if (touches.empty()) {
      return getOrCreateNode(net_grid, scratch, layer_id, via_loc, false);
    }

    // Project via terminal onto nearest wire centerline so off-center vias
    // preserve exact longitudinal wire resistance.
    const Touch* best = &touches.front();
    for (std::size_t k = 1; k < touches.size(); ++k) {
      if (touches[k].dist_sq < best->dist_sq) {
        best = &touches[k];
      }
    }
    const std::size_t via_node = getOrCreateNode(net_grid, scratch, layer_id, best->projected, false);
    for (const auto& touch : touches) {
      if (touch.projected == best->projected) {
        appendSegmentNode(scratch, touch.seg_idx, via_node);
      } else {
        const std::size_t other_node = getOrCreateNode(net_grid, scratch, layer_id, touch.projected, false);
        appendSegmentNode(scratch, touch.seg_idx, other_node);
        const auto& seg = phys_net.wires[touch.seg_idx];
        scratch.transverse_bridges.push_back(TransverseBridge{
            via_node,
            other_node,
            layer_id,
            seg.layer_name,
            seg.width,
        });
      }
    }
    return via_node;
  };

  for (std::size_t via_idx = 0; via_idx < phys_net.vias.size(); ++via_idx) {
    const auto& via = phys_net.vias[via_idx];
    scratch.via_bottom_nodes[via_idx] = attachSide(via.bottom_layer_id, via.location);
    scratch.via_top_nodes[via_idx] = attachSide(via.top_layer_id, via.location);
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
        ViaLandingRef{via_idx, false, "via_bottom"});
    via_landings[ViaPointKey{via.top_layer_name, via.location.x, via.location.y}].push_back(
        ViaLandingRef{via_idx, true, "via_top"});
  }

  std::vector<std::size_t> wire_indices;
  for (const auto& source : sources) {
    if (source.net_name != phys_net.name) {
      continue;
    }
    bool connected = false;
    auto recordSourceNode = [&](std::size_t node_id, const char* kind, std::size_t element_index) {
      net_grid.nodes[node_id].is_source = true;
      markSourceNodeId(net_grid, scratch, node_id);
      const Point snapped = net_grid.nodes[node_id].location;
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
        const std::size_t node_id = ref.is_top ? scratch.via_top_nodes[ref.via_idx] : scratch.via_bottom_nodes[ref.via_idx];
        recordSourceNode(node_id, ref.kind, ref.via_idx);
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
      const std::size_t node_id = getOrCreateNode(net_grid, scratch, seg.layer_id, candidate.snapped, true);
      recordSourceNode(node_id, "wire", candidate.segment_idx);
      appendSegmentNode(scratch, candidate.segment_idx, node_id);
    }

    if (!connected) {
      throw std::runtime_error("PLOC source " + source.name + " is not on routed net " + phys_net.name + " at " + source.layer_name
                               + " (" + std::to_string(source.location.x) + "," + std::to_string(source.location.y) + ") DBU");
    }
  }
}

void attachPinNodes(const PhysicalNet& phys_net, const WireSpatialIndex& wire_index, const ViaSpatialIndex& via_index,
                    NetGrid& net_grid, NetBuildScratch& scratch,
                    const std::unordered_set<uint64_t>* skip_instances)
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
    if (skip_instances != nullptr && skip_instances->contains(pin.instance_id)) {
      continue;
    }
    std::set<std::size_t> pin_nodes;
    wire_index.queryBox(pin.layer_id, pin.box.low_x, pin.box.low_y, pin.box.high_x, pin.box.high_y, candidates);
    for (std::size_t seg_idx : candidates) {
      const auto& seg = phys_net.wires[seg_idx];
      Point contact;
      if (pinWireConnectionPoint(seg, pin, contact)) {
        const std::size_t node_id = getOrCreateNode(net_grid, scratch, pin.layer_id, contact, false);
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
          const std::size_t node_id = (via.top_layer_id == pin.layer_id) ? scratch.via_top_nodes[via_idx]
                                                                         : scratch.via_bottom_nodes[via_idx];
          pin_nodes.insert(node_id);
        }
      }
    }
    if (pin_nodes.empty()) {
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

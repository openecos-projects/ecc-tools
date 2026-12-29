// SPDX-License-Identifier: MulanPSL-2.0
#include "ieco/routing_view.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <queue>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ieco/design_view.hpp"

namespace ieco {

namespace {

struct NodeKey3D {
  int32_t x = 0;
  int32_t y = 0;
  int32_t layer = 0;
  bool operator==(const NodeKey3D& o) const {
    return x == o.x && y == o.y && layer == o.layer;
  }
};

struct NodeKey3DHash {
  size_t operator()(const NodeKey3D& k) const noexcept {
    uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(k.x));
    h = (h * 0x9e3779b97f4a7c15ULL) ^ static_cast<uint64_t>(static_cast<uint32_t>(k.y));
    h = (h * 0x9e3779b97f4a7c15ULL) ^ static_cast<uint64_t>(static_cast<uint32_t>(k.layer));
    return static_cast<size_t>(h ^ (h >> 32));
  }
};

LayerRcEntry resolveLayerRc(int32_t layer_idx,
                            std::span<const LayerRcEntry> override_table,
                            const std::vector<RoutingLayerInfo>& lef_layers) {
  if (!override_table.empty()) {
    const int32_t clamped =
        std::clamp(layer_idx, 0, static_cast<int32_t>(override_table.size()) - 1);
    const auto& e = override_table[static_cast<size_t>(clamped)];
    if (e.res_ohm_per_m > 0.0 || e.cap_f_per_m > 0.0) {
      return e;
    }
  }
  if (!lef_layers.empty()) {
    const int32_t clamped =
        std::clamp(layer_idx, 0, static_cast<int32_t>(lef_layers.size()) - 1);
    const auto& rl = lef_layers[static_cast<size_t>(clamped)];
    if (rl.res_ohm_per_m > 0.0 || rl.cap_f_per_m > 0.0) {
      return {rl.res_ohm_per_m, rl.cap_f_per_m, rl.via_res_ohm > 0.0 ? rl.via_res_ohm : 5.0};
    }
    // Fallback to any layer with valid LEF RC
    for (const auto& other : lef_layers) {
      if (other.res_ohm_per_m > 0.0 || other.cap_f_per_m > 0.0) {
        return {other.res_ohm_per_m, other.cap_f_per_m,
                other.via_res_ohm > 0.0 ? other.via_res_ohm : 5.0};
      }
    }
  }
  // Safe physical fallback when LEF omits RESISTANCE/CAPACITANCE (~2 Ohm/um, 0.2 fF/um)
  return {2.0e6, 2.0e-10, 5.0};
}

}  // namespace

NetRcTree extractNetRcFromSegments(const DesignView& design, const RouteTree3D& tree,
                                   std::span<const LayerRcEntry> layer_rc_override) {
  NetRcTree out;
  out.net = tree.net;
  if (!design.isAttached() || !design.isNetAlive(tree.net) || tree.segments.empty()) {
    return out;
  }

  const double dbu_per_m = static_cast<double>(std::max(1, design.dbuPerMicron())) * 1e6;
  const auto& lef_layers = design.routingLayers();

  std::unordered_map<NodeKey3D, uint32_t, NodeKey3DHash> key_to_node;
  std::vector<NodeKey3D> node_coords;

  auto getOrAddNode = [&](int32_t x, int32_t y, int32_t layer) -> uint32_t {
    NodeKey3D k{x, y, layer};
    auto it = key_to_node.find(k);
    if (it != key_to_node.end()) return it->second;
    const uint32_t id = static_cast<uint32_t>(node_coords.size());
    key_to_node.emplace(k, id);
    node_coords.push_back(k);
    return id;
  };

  struct RawEdge {
    uint32_t u = 0;
    uint32_t v = 0;
    double r_ohm = 0.0;
    double c_f = 0.0;
  };
  std::vector<RawEdge> raw_edges;
  raw_edges.reserve(tree.segments.size());

  for (const auto& seg : tree.segments) {
    const uint32_t u = getOrAddNode(seg.x1, seg.y1, seg.layer1);
    const uint32_t v = getOrAddNode(seg.x2, seg.y2, seg.layer2);
    if (u == v) continue;

    double r_ohm = 0.0;
    double c_f = 0.0;
    const double len_dbu =
        static_cast<double>(std::abs(static_cast<int64_t>(seg.x2) - static_cast<int64_t>(seg.x1))) +
        static_cast<double>(std::abs(static_cast<int64_t>(seg.y2) - static_cast<int64_t>(seg.y1)));
    if (len_dbu > 0.0) {
      const int32_t wire_layer = std::min(seg.layer1, seg.layer2);
      const LayerRcEntry rc = resolveLayerRc(wire_layer, layer_rc_override, lef_layers);
      const double len_m = len_dbu / dbu_per_m;
      r_ohm += len_m * rc.res_ohm_per_m;
      c_f += len_m * rc.cap_f_per_m;
    }
    if (seg.layer1 != seg.layer2) {
      const int32_t lo = std::min(seg.layer1, seg.layer2);
      const int32_t hi = std::max(seg.layer1, seg.layer2);
      for (int32_t l = lo; l < hi; ++l) {
        const LayerRcEntry rc = resolveLayerRc(l, layer_rc_override, lef_layers);
        r_ohm += (rc.via_res_ohm > 0.0) ? rc.via_res_ohm : 5.0;
      }
    }
    raw_edges.push_back({u, v, r_ohm, c_f});
  }

  const uint32_t num_nodes = static_cast<uint32_t>(node_coords.size());
  if (num_nodes == 0) return out;

  out.node_pins.assign(num_nodes, kInvalidId);
  out.node_cap_f.assign(num_nodes, 0.0);

  // Anchor each alive pin on the net to its nearest 3D node (preferring lowest layer on ties)
  const auto npins = design.netPins(tree.net);
  const PinId drv = design.netDriverPin(tree.net);
  uint32_t root_node = 0;

  for (PinId pid : npins) {
    if (!design.isPinAlive(pid)) continue;
    const PointDbu ploc = design.pinLocation(pid);
    uint32_t best_node = kInvalidId;
    int64_t best_dist = std::numeric_limits<int64_t>::max();
    int32_t best_layer = std::numeric_limits<int32_t>::max();
    // Always anchor to the globally nearest route-tree node (never skip an already-occupied
    // node, which previously forced co-located / same-GCell pins to jump to distant nodes and
    // fabricate huge phantom wire stubs!).
    for (uint32_t ni = 0; ni < num_nodes; ++ni) {
      const int64_t dist = std::abs(int64_t(node_coords[ni].x) - int64_t(ploc.x)) +
                           std::abs(int64_t(node_coords[ni].y) - int64_t(ploc.y));
      if (dist < best_dist || (dist == best_dist && node_coords[ni].layer < best_layer)) {
        best_dist = dist;
        best_layer = node_coords[ni].layer;
        best_node = ni;
      }
    }
    if (best_node == kInvalidId) continue;
    if (best_dist == 0 && out.node_pins[best_node] == kInvalidId) {
      out.node_pins[best_node] = pid;
    } else {
      // Spawn a dedicated leaf pin node attached to the true nearest route-tree node
      // (zero-length stub when co-located with an already-anchored pin, or exact Manhattan
      // pin-access stub when best_dist > 0).
      const uint32_t pin_node = static_cast<uint32_t>(out.node_pins.size());
      out.node_pins.push_back(pid);
      out.node_cap_f.push_back(0.0);
      node_coords.push_back({ploc.x, ploc.y, node_coords[best_node].layer});
      const double stub_m =
          (best_dist > 0) ? (static_cast<double>(best_dist) / dbu_per_m) : 0.0;
      const LayerRcEntry rc =
          resolveLayerRc(node_coords[best_node].layer, layer_rc_override, lef_layers);
      raw_edges.push_back({best_node, pin_node, stub_m * rc.res_ohm_per_m,
                           stub_m * rc.cap_f_per_m});
      best_node = pin_node;
    }
    if (pid == drv) root_node = best_node;
  }

  // Extract a clean spanning tree rooted at the driver so Elmore RC is acyclic
  const uint32_t total_nodes = static_cast<uint32_t>(out.node_pins.size());
  std::vector<std::vector<std::pair<uint32_t, size_t>>> adj(total_nodes);
  for (size_t ei = 0; ei < raw_edges.size(); ++ei) {
    const auto& e = raw_edges[ei];
    adj[e.u].push_back({e.v, ei});
    adj[e.v].push_back({e.u, ei});
  }

  std::vector<uint8_t> visited(total_nodes, 0);
  std::queue<uint32_t> q;
  visited[root_node] = 1;
  q.push(root_node);
  out.segments.reserve(raw_edges.size());
  while (!q.empty()) {
    const uint32_t u = q.front();
    q.pop();
    for (const auto& [v, ei] : adj[u]) {
      if (!visited[v]) {
        visited[v] = 1;
        q.push(v);
        out.segments.push_back({u, v, raw_edges[ei].r_ohm, raw_edges[ei].c_f});
      }
    }
  }

  // Connect any disconnected pin node directly to root via Manhattan wire fallback
  const LayerRcEntry fallback_rc = resolveLayerRc(0, layer_rc_override, lef_layers);
  for (uint32_t ni = 0; ni < total_nodes; ++ni) {
    if (!visited[ni] && out.node_pins[ni] != kInvalidId) {
      const double dist_m =
          (static_cast<double>(std::abs(static_cast<int64_t>(node_coords[ni].x) - static_cast<int64_t>(node_coords[root_node].x))) +
           static_cast<double>(std::abs(static_cast<int64_t>(node_coords[ni].y) - static_cast<int64_t>(node_coords[root_node].y)))) /
          dbu_per_m;
      out.segments.push_back(
          {root_node, ni, dist_m * fallback_rc.res_ohm_per_m, dist_m * fallback_rc.cap_f_per_m});
      visited[ni] = 1;
    }
  }

  return out;
}

}  // namespace ieco

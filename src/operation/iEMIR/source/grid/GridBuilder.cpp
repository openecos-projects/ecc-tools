// SPDX-License-Identifier: MulanPSL-2.0
#include "GridBuilder.hpp"

#include <algorithm>
#include <cmath>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_set>

namespace iemir {

namespace detail {

std::size_t getOrCreateNode(NetGrid& net_grid, NetBuildScratch& scratch, int32_t layer_id, Point pt, bool is_source)
{
  const NodeCoordKey key{layer_id, pt.x, pt.y};
  if (auto found = scratch.coord_to_node.find(key); found != scratch.coord_to_node.end()) {
    if (is_source) {
      net_grid.nodes[found->second].is_source = true;
    }
    return found->second;
  }
  const std::size_t id = net_grid.nodes.size();
  net_grid.nodes.push_back(GridNode{id, layer_id, pt, is_source});
  scratch.coord_to_node.emplace(key, id);
  return id;
}

void appendSegmentNode(NetBuildScratch& scratch, std::size_t segment_idx, std::size_t node_id)
{
  scratch.segment_nodes[segment_idx].push_back(node_id);
}

void markSourceNodeId(NetGrid& net_grid, NetBuildScratch& scratch, std::size_t node_id)
{
  if (scratch.source_node_set.insert(node_id).second) {
    net_grid.source_node_ids.push_back(node_id);
  }
}

}  // namespace detail

namespace {

struct WireEdgeKey
{
  std::size_t lo = 0;
  std::size_t hi = 0;
  bool operator==(const WireEdgeKey&) const = default;
};

struct WireEdgeKeyHash
{
  std::size_t operator()(const WireEdgeKey& key) const noexcept
  {
    std::size_t h = std::hash<std::size_t>{}(key.lo);
    h ^= std::hash<std::size_t>{}(key.hi) + 0x9e3779b97f4a7c15ULL + (h << 6U) + (h >> 2U);
    return h;
  }
};

void buildWireEdges(const PhysicalNet& phys_net, const Technology& technology, double temperature_c,
                    NetGrid& net_grid, detail::NetBuildScratch& scratch)
{
  std::unordered_set<WireEdgeKey, WireEdgeKeyHash> seen_wire_edges;
  seen_wire_edges.reserve(phys_net.wires.size() * 2);

  for (std::size_t seg_idx = 0; seg_idx < phys_net.wires.size(); ++seg_idx) {
    const auto& seg = phys_net.wires[seg_idx];
    auto& node_ids = scratch.segment_nodes[seg_idx];
    const bool sort_by_x = std::abs(seg.start.x - seg.end.x) >= std::abs(seg.start.y - seg.end.y);
    std::sort(node_ids.begin(), node_ids.end(), [&](std::size_t a, std::size_t b) {
      const auto& na = net_grid.nodes[a];
      const auto& nb = net_grid.nodes[b];
      const int32_t ca = sort_by_x ? na.location.x : na.location.y;
      const int32_t cb = sort_by_x ? nb.location.x : nb.location.y;
      if (ca != cb) {
        return ca < cb;
      }
      return a < b;
    });
    node_ids.erase(std::unique(node_ids.begin(), node_ids.end()), node_ids.end());

    const MetalRule* rule = technology.findMetal(seg.layer_name);
    if (rule == nullptr || rule->resistance_per_square <= 0.0) {
      throw std::runtime_error("The technology file has no sheet resistance for routing layer " + seg.layer_name + "!");
    }
    const double r_per_sq = rule->resistancePerSquareAt(temperature_c);
    if (seg.width <= 0 || !std::isfinite(r_per_sq) || r_per_sq <= 0.0) {
      throw std::runtime_error("Invalid wire resistance or width on layer " + seg.layer_name);
    }

    for (std::size_t k = 1; k < node_ids.size(); ++k) {
      const std::size_t n0 = node_ids[k - 1];
      const std::size_t n1 = node_ids[k];
      if (n0 == n1) {
        continue;
      }
      const auto& p0 = net_grid.nodes[n0].location;
      const auto& p1 = net_grid.nodes[n1].location;
      const int32_t length = std::abs(p0.x - p1.x) + std::abs(p0.y - p1.y);
      if (length == 0) {
        continue;
      }
      const WireEdgeKey key{std::min(n0, n1), std::max(n0, n1)};
      if (!seen_wire_edges.insert(key).second) {
        continue;
      }
      const double resistance = r_per_sq * static_cast<double>(length) / static_cast<double>(seg.width);
      if (!std::isfinite(resistance) || resistance <= 0.0) {
        throw std::runtime_error("Invalid computed wire resistance on layer " + seg.layer_name);
      }
      GridEdge edge;
      edge.id = net_grid.edges.size();
      edge.kind = EdgeKind::kWire;
      edge.first_node = n0;
      edge.second_node = n1;
      edge.resistance_ohm = resistance;
      edge.em_checkable = seg.em_checkable;
      edge.wire = WireGeometry{seg.layer_id, seg.layer_name, seg.width, length};
      net_grid.edges.push_back(std::move(edge));
    }
  }
}

void buildViaEdges(const PhysicalNet& phys_net, const Technology& technology, NetGrid& net_grid, detail::NetBuildScratch& scratch)
{
  for (const auto& via : phys_net.vias) {
    const std::size_t bottom_id = detail::getOrCreateNode(net_grid, scratch, via.bottom_layer_id, via.location, false);
    const std::size_t top_id = detail::getOrCreateNode(net_grid, scratch, via.top_layer_id, via.location, false);
    if (bottom_id == top_id) {
      continue;
    }
    const ViaRule* rule = technology.findVia(via.cut_layer_name);
    if (rule == nullptr || rule->resistance_per_cut <= 0.0 || via.cut_count <= 0) {
      throw std::runtime_error("The technology file has no valid resistance for cut layer " + via.cut_layer_name + "!");
    }
    const double resistance = rule->resistance_per_cut / static_cast<double>(via.cut_count);
    if (!std::isfinite(resistance) || resistance <= 0.0) {
      throw std::runtime_error("Invalid computed via resistance on cut layer " + via.cut_layer_name);
    }

    // Parallel physical vias are intentionally preserved as separate electrical branches.
    GridEdge edge;
    edge.id = net_grid.edges.size();
    edge.kind = EdgeKind::kVia;
    edge.first_node = bottom_id;
    edge.second_node = top_id;
    edge.resistance_ohm = resistance;
    edge.em_checkable = true;
    edge.via = ViaGeometry{
        via.name,
        via.bottom_layer_name,
        via.cut_layer_name,
        via.location,
        via.cut_count,
        via.cut_area_um2,
        via.cut_box,
    };
    net_grid.edges.push_back(std::move(edge));
  }
}

void verifyConnectivity(const NetGrid& net_grid)
{
  if (net_grid.source_node_ids.empty()) {
    throw std::runtime_error("The power graph does not have a PLOC or IO source: " + net_grid.net_name);
  }
  const std::size_t n = net_grid.nodes.size();
  std::vector<std::vector<std::size_t>> adj(n);
  for (const auto& edge : net_grid.edges) {
    adj[edge.first_node].push_back(edge.second_node);
    adj[edge.second_node].push_back(edge.first_node);
  }
  std::vector<uint8_t> visited(n, 0);
  std::queue<std::size_t> queue;
  for (std::size_t src : net_grid.source_node_ids) {
    if (!visited[src]) {
      visited[src] = 1;
      queue.push(src);
    }
  }
  std::size_t visited_count = 0;
  while (!queue.empty()) {
    const std::size_t u = queue.front();
    queue.pop();
    ++visited_count;
    for (std::size_t v : adj[u]) {
      if (!visited[v]) {
        visited[v] = 1;
        queue.push(v);
      }
    }
  }
  if (visited_count != n) {
    throw std::runtime_error("The power graph is disconnected on net " + net_grid.net_name + "!");
  }
}

}  // namespace

PowerGrid buildPowerGrid(const Design& design, const Technology& technology, const std::vector<PowerSource>& sources,
                         double temperature_c)
{
  validatePowerSources(sources, design);

  std::set<std::string> sourced_nets;
  for (const auto& source : sources) {
    sourced_nets.insert(source.net_name);
  }

  PowerGrid grid;
  for (const auto& phys_net : design.nets) {
    if (!sources.empty() && !sourced_nets.contains(phys_net.name)) {
      continue;
    }
    NetGrid net_grid;
    net_grid.net_name = phys_net.name;
    net_grid.net_type = phys_net.type;

    const detail::WireSpatialIndex wire_index(phys_net.wires);
    const detail::ViaSpatialIndex via_index(phys_net.vias);
    detail::NetBuildScratch scratch(phys_net.wires.size());

    detail::addWireEndpointAndIntersectionNodes(phys_net, wire_index, net_grid, scratch);
    detail::attachViaNodes(phys_net, wire_index, net_grid, scratch);
    detail::attachConfiguredSources(phys_net, wire_index, sources, net_grid, scratch, grid.source_contacts);
    detail::attachPinNodes(phys_net, wire_index, via_index, net_grid, scratch);
    buildWireEdges(phys_net, technology, temperature_c, net_grid, scratch);
    buildViaEdges(phys_net, technology, net_grid, scratch);
    verifyConnectivity(net_grid);

    grid.nets.push_back(std::move(net_grid));
  }
  return grid;
}

}  // namespace iemir

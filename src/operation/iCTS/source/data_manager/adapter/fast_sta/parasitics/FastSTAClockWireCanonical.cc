// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/** @file FastSTAClockWireCanonical.cc
 *  @brief Union shared same-layer geometry and remove redundant route cycles.
 */
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <queue>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockWire.hh"
#include "boost/geometry.hpp"
#include "boost/geometry/index/rtree.hpp"

namespace icts {
namespace {
namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
using Point = bg::model::point<int, 2, bg::cs::cartesian>;
using Box = bg::model::box<Point>;
using Entry = std::pair<Box, std::size_t>;
using Index = bgi::rtree<Entry, bgi::quadratic<16>>;
using Key = std::tuple<int, int, int>;

auto key(const FastStaRcNode& node) -> Key
{
  return {node.details().routing_layer, node.location.x_dbu, node.location.y_dbu};
}

auto lineBox(const FastStaRcNode& a, const FastStaRcNode& b) -> Box
{
  return {Point{std::min(a.location.x_dbu, b.location.x_dbu), std::min(a.location.y_dbu, b.location.y_dbu)},
          Point{std::max(a.location.x_dbu, b.location.x_dbu), std::max(a.location.y_dbu, b.location.y_dbu)}};
}

auto length(const FastStaRcNode& a, const FastStaRcNode& b) -> int64_t
{
  return std::abs(static_cast<int64_t>(a.location.x_dbu) - b.location.x_dbu) + std::abs(static_cast<int64_t>(a.location.y_dbu) - b.location.y_dbu);
}

auto shortestPathTree(const std::vector<FastStaRcNode>& nodes, const std::vector<FastStaRcEdge>& edges, FastStaRcNodeId root) -> std::vector<FastStaRcEdge>
{
  std::vector<std::vector<FastStaRcNodeId>> adjacent(nodes.size());
  for (const auto& edge : edges) {
    adjacent[edge.from].push_back(edge.to);
    adjacent[edge.to].push_back(edge.from);
  }
  using Visit = std::pair<int64_t, FastStaRcNodeId>;
  std::priority_queue<Visit, std::vector<Visit>, std::greater<>> pending;
  std::vector<int64_t> distance(nodes.size(), std::numeric_limits<int64_t>::max());
  std::vector<FastStaRcNodeId> parent(nodes.size(), kInvalidFastStaRcNodeId);
  distance[root] = 0;
  pending.emplace(0, root);
  while (!pending.empty()) {
    const auto [cost, node] = pending.top();
    pending.pop();
    if (cost != distance[node])
      continue;
    for (const auto next : adjacent[node]) {
      const auto leg = length(nodes[node], nodes[next]);
      if (cost >= std::numeric_limits<int64_t>::max() - leg)
        continue;
      const auto candidate = cost + leg;
      if (candidate < distance[next]) {
        distance[next] = candidate;
        parent[next] = node;
        pending.emplace(candidate, next);
      } else if (candidate == distance[next] && node < parent[next]) {
        parent[next] = node;
      }
    }
  }
  std::vector<FastStaRcEdge> tree;
  tree.reserve(nodes.size() - 1);
  for (FastStaRcNodeId i = 0; i < nodes.size(); ++i) {
    if (parent[i] != kInvalidFastStaRcNodeId)
      tree.push_back({.from = parent[i], .to = i});
  }
  return tree;
}

auto canonicalizeTree(FastStaNetParasitic& parasitic, bool affine) -> bool
{
  if (parasitic.rootRcNodeId() >= parasitic.rc_nodes.size())
    return false;
  const auto coordinate = [affine](const FastStaRcNode& node) -> Key { return affine ? Key{0, node.location.x_dbu, node.location.y_dbu} : key(node); };
  std::vector<FastStaRcNode> nodes;
  nodes.reserve(parasitic.rc_nodes.size());
  std::map<Key, std::size_t> ids;
  std::vector<std::size_t> remap;
  for (const auto& node : parasitic.rc_nodes) {
    if ((!affine && node.details().routing_layer < 0) || node.details().cap_pf != 0 || node.wire_cap_pf != 0 || node.pin_cap_pf != 0
        || node.details().ground_cap_pf != 0 || node.details().coupling_cap_pf != 0 || node.driver_wire_cap_pf != 0)
      return false;
    const auto [it, inserted] = ids.emplace(coordinate(node), nodes.size());
    if (inserted)
      nodes.push_back(node);
    auto& target = nodes[it->second];
    if (!inserted && !node.details().terminals.empty()) {
      auto& terminals = target.editDetails().terminals;
      terminals.insert(terminals.end(), node.details().terminals.begin(), node.details().terminals.end());
    }
    if (node.terminal_node_id != kInvalidFastStaNodeId)
      target.editDetails().terminals.push_back(node.terminal_node_id);
    remap.push_back(it->second);
  }
  for (auto& node : nodes) {
    if (!node.details().terminals.empty()) {
      auto& terminals = node.editDetails().terminals;
      std::ranges::sort(terminals);
      terminals.erase(std::ranges::unique(terminals).begin(), terminals.end());
      node.terminal_node_id = terminals.front();
    }
  }
  const auto root = remap[parasitic.rootRcNodeId()];
  std::vector<FastStaRcEdge> raw;
  struct OrthogonalWires
  {
    std::vector<Entry> horizontal;
    std::vector<Entry> vertical;
  };
  std::map<int, OrthogonalWires> wire_entries;
  std::set<std::pair<std::size_t, std::size_t>> affine_segments;
  for (auto edge : parasitic.rc_edges) {
    if (edge.from >= remap.size() || edge.to >= remap.size() || !std::isfinite(edge.resistance_ohm) || edge.resistance_ohm < 0 || edge.capacitance_pf != 0
        || edge.ground_capacitance_pf != 0 || edge.coupling_capacitance_pf != 0 || edge.driver_capacitance_pf != 0)
      return false;
    edge.from = remap[edge.from];
    edge.to = remap[edge.to];
    if (edge.from == edge.to) {
      if (edge.resistance_ohm != 0)
        return false;
      continue;
    }
    const auto& a = nodes[edge.from];
    const auto& b = nodes[edge.to];
    if (affine && !affine_segments.insert(std::minmax(edge.from, edge.to)).second)
      continue;
    if (affine || a.details().routing_layer == b.details().routing_layer) {
      const bool horizontal = a.location.y_dbu == b.location.y_dbu;
      const bool vertical = a.location.x_dbu == b.location.x_dbu;
      if (horizontal || vertical) {
        auto& wires = wire_entries[std::get<0>(coordinate(a))];
        (horizontal ? wires.horizontal : wires.vertical).emplace_back(lineBox(a, b), raw.size());
      } else if (!affine) {
        return false;
      }
    } else if (length(a, b) != 0 || std::abs(a.details().routing_layer - b.details().routing_layer) != 1) {
      return false;
    }
    raw.push_back(edge);
  }
  // Create same-layer crossing vertices. Collinear overlaps need only their
  // existing endpoints, picked up by the point index in the following pass.
  for (const auto& [layer, wires] : wire_entries) {
    const Index vertical(wires.vertical.begin(), wires.vertical.end());
    for (const auto& [box, i] : wires.horizontal) {
      const auto y = nodes[raw[i].from].location.y_dbu;
      for (auto it = vertical.qbegin(bgi::intersects(box)); it != vertical.qend(); ++it) {
        const FastStaPoint point{nodes[raw[it->second].from].location.x_dbu, y};
        if (ids.try_emplace(Key{layer, point.x_dbu, point.y_dbu}, nodes.size()).second) {
          FastStaRcNode node;
          node.location = point;
          if (!affine) {
            node.editDetails().name = nodes[root].details().name + "@cross" + std::to_string(nodes.size());
            node.editDetails().routing_layer = layer;
          }
          nodes.push_back(std::move(node));
        }
      }
    }
  }
  std::map<int, std::vector<Entry>> point_entries;
  for (std::size_t i = 0; i < nodes.size(); ++i)
    point_entries[std::get<0>(coordinate(nodes[i]))].emplace_back(lineBox(nodes[i], nodes[i]), i);
  std::map<int, Index> points;
  for (const auto& [layer, entries] : point_entries)
    points.emplace(layer, Index{entries.begin(), entries.end()});
  std::map<std::pair<std::size_t, std::size_t>, double> unique;
  const auto insert = [&](std::size_t a, std::size_t b, double resistance) -> bool {
    const auto [it, added] = unique.emplace(std::minmax(a, b), resistance);
    // A physical duplicate must have the same R density/via R. Do not choose
    // the cheaper record when conflicting electrical descriptions overlap.
    return added || std::abs(it->second - resistance) <= 16 * std::numeric_limits<double>::epsilon() * std::max(std::abs(it->second), std::abs(resistance));
  };
  for (const auto& edge : raw) {
    const auto& a = nodes[edge.from];
    const auto& b = nodes[edge.to];
    const bool diagonal = a.location.x_dbu != b.location.x_dbu && a.location.y_dbu != b.location.y_dbu;
    if (diagonal || (!affine && a.details().routing_layer != b.details().routing_layer)) {
      if (!insert(edge.from, edge.to, edge.resistance_ohm))
        return false;
      continue;
    }
    std::vector<std::size_t> cuts;
    const auto& index = points.at(std::get<0>(coordinate(a)));
    for (auto it = index.qbegin(bgi::intersects(lineBox(a, b))); it != index.qend(); ++it)
      cuts.push_back(it->second);
    std::ranges::sort(cuts, [&](auto x, auto y) -> bool { return coordinate(nodes[x]) < coordinate(nodes[y]); });
    const auto total_length = length(a, b);
    if (total_length <= 0)
      return false;
    for (std::size_t i = 1; i < cuts.size(); ++i) {
      const auto distance = length(nodes[cuts[i - 1]], nodes[cuts[i]]);
      if (!insert(cuts[i - 1], cuts[i], edge.resistance_ohm * static_cast<double>(distance) / static_cast<double>(total_length)))
        return false;
    }
  }
  std::vector<FastStaRcEdge> edges;
  edges.reserve(unique.size());
  for (const auto& [ends, resistance] : unique)
    edges.push_back({.from = ends.first, .to = ends.second, .resistance_ohm = resistance});
  std::vector<FastStaRcEdge> tree;
  if (affine) {
    tree = shortestPathTree(nodes, edges, root);
  } else {
    std::ranges::sort(edges, [&](const auto& a, const auto& b) -> bool {
      const auto ordered = [&](const auto& edge) -> std::tuple<double, Key, Key> {
        auto x = key(nodes[edge.from]), y = key(nodes[edge.to]);
        return std::tuple{edge.resistance_ohm, std::min(x, y), std::max(x, y)};
      };
      return ordered(a) < ordered(b);
    });
    std::vector<std::size_t> parents(nodes.size());
    std::iota(parents.begin(), parents.end(), 0);
    const auto representative = [&](std::size_t i) -> std::size_t {
      while (parents[i] != i) {
        parents[i] = parents[parents[i]];
        i = parents[i];
      }
      return i;
    };
    for (const auto& edge : edges) {
      const auto a = representative(edge.from), b = representative(edge.to);
      if (a != b) {
        tree.push_back(edge);
        parents[b] = a;
      }
    }
  }
  if (tree.size() + 1 != nodes.size())
    return false;
  std::vector<std::vector<std::size_t>> adjacent(nodes.size());
  std::vector<std::size_t> degree(nodes.size()), pending;
  for (std::size_t i = 0; i < tree.size(); ++i) {
    adjacent[tree[i].from].push_back(i);
    adjacent[tree[i].to].push_back(i);
  }
  const auto removable = [&](std::size_t i) -> bool { return i != root && nodes[i].details().terminals.empty(); };
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    degree[i] = adjacent[i].size();
    if (degree[i] <= 1 && removable(i))
      pending.push_back(i);
  }
  std::vector<bool> removed_node(nodes.size()), removed_edge(tree.size());
  while (!pending.empty()) {
    const auto i = pending.back();
    pending.pop_back();
    if (removed_node[i])
      continue;
    removed_node[i] = true;
    for (const auto edge : adjacent[i]) {
      if (removed_edge[edge])
        continue;
      removed_edge[edge] = true;
      const auto other = tree[edge].from == i ? tree[edge].to : tree[edge].from;
      if (--degree[other] <= 1 && removable(other))
        pending.push_back(other);
    }
  }
  FastStaNetParasitic result;
  std::vector<std::size_t> compact(nodes.size());
  std::set<FastStaNodeId> terminals;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    if (removed_node[i])
      continue;
    for (const auto terminal : nodes[i].details().terminals) {
      if (!terminals.insert(terminal).second)
        return false;
    }
    compact[i] = result.rc_nodes.size();
    result.rc_nodes.push_back(std::move(nodes[i]));
  }
  for (std::size_t i = 0; i < tree.size(); ++i) {
    if (!removed_edge[i]) {
      auto edge = tree[i];
      edge.from = compact[edge.from];
      edge.to = compact[edge.to];
      result.rc_edges.push_back(edge);
    }
  }
  result.setRootRcNodeId(compact[root]);
  parasitic = std::move(result);
  return true;
}
}  // namespace

auto FastStaClockWire::canonicalizePhysicalTree(FastStaNetParasitic& parasitic) -> bool
{
  return canonicalizeTree(parasitic, false);
}

auto FastStaClockWire::canonicalizeAffineGeometry(FastStaNetParasitic& parasitic) -> bool
{
  return canonicalizeTree(parasitic, true);
}
}  // namespace icts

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
  return {node.routing_layer, node.location.x_dbu, node.location.y_dbu};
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
}  // namespace

auto FastStaClockWire::canonicalizePhysicalTree(FastStaNetParasitic& parasitic) -> bool
{
  if (parasitic.root_rc_node_id >= parasitic.rc_nodes.size())
    return false;
  std::vector<FastStaRcNode> nodes;
  std::map<Key, std::size_t> ids;
  std::vector<std::size_t> remap;
  for (const auto& node : parasitic.rc_nodes) {
    if (node.routing_layer < 0 || node.cap_pf != 0 || node.wire_cap_pf != 0 || node.pin_cap_pf != 0 || node.ground_cap_pf != 0 || node.coupling_cap_pf != 0
        || node.driver_wire_cap_pf != 0 || node.driver_cap_pf != 0)
      return false;
    const auto [it, inserted] = ids.emplace(key(node), nodes.size());
    if (inserted)
      nodes.push_back(node);
    auto& target = nodes[it->second];
    target.terminal_node_ids.insert(target.terminal_node_ids.end(), node.terminal_node_ids.begin(), node.terminal_node_ids.end());
    if (node.terminal_node_id != kInvalidFastStaNodeId)
      target.terminal_node_ids.push_back(node.terminal_node_id);
    remap.push_back(it->second);
  }
  for (auto& node : nodes) {
    std::ranges::sort(node.terminal_node_ids);
    node.terminal_node_ids.erase(std::ranges::unique(node.terminal_node_ids).begin(), node.terminal_node_ids.end());
    node.terminal_node_id = node.terminal_node_ids.empty() ? kInvalidFastStaNodeId : node.terminal_node_ids.front();
  }
  const auto root = remap[parasitic.root_rc_node_id];
  std::vector<FastStaRcEdge> raw;
  std::map<int, std::vector<Entry>> wire_entries;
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
    if (a.routing_layer == b.routing_layer) {
      if (a.location.x_dbu != b.location.x_dbu && a.location.y_dbu != b.location.y_dbu)
        return false;
      wire_entries[a.routing_layer].emplace_back(lineBox(a, b), raw.size());
    } else if (length(a, b) != 0 || std::abs(a.routing_layer - b.routing_layer) != 1) {
      return false;
    }
    raw.push_back(edge);
  }
  // Create same-layer crossing vertices. Collinear overlaps need only their
  // existing endpoints, picked up by the point index in the following pass.
  for (const auto& [layer, entries] : wire_entries) {
    const Index index(entries.begin(), entries.end());
    for (const auto& [box, i] : entries) {
      const auto a = nodes[raw[i].from], b = nodes[raw[i].to];
      const bool horizontal = a.location.y_dbu == b.location.y_dbu;
      for (auto it = index.qbegin(bgi::intersects(box)); it != index.qend(); ++it) {
        const auto j = it->second;
        if (j <= i)
          continue;
        const auto c = nodes[raw[j].from], d = nodes[raw[j].to];
        if (horizontal == (c.location.y_dbu == d.location.y_dbu))
          continue;
        const FastStaPoint point = horizontal ? FastStaPoint{c.location.x_dbu, a.location.y_dbu} : FastStaPoint{a.location.x_dbu, c.location.y_dbu};
        const auto [found, inserted] = ids.emplace(Key{layer, point.x_dbu, point.y_dbu}, nodes.size());
        if (inserted) {
          FastStaRcNode node;
          node.name = nodes[root].name + "@cross" + std::to_string(nodes.size());
          node.location = point;
          node.routing_layer = layer;
          nodes.push_back(std::move(node));
        }
      }
    }
  }
  std::map<int, std::vector<Entry>> point_entries;
  for (std::size_t i = 0; i < nodes.size(); ++i)
    point_entries[nodes[i].routing_layer].emplace_back(lineBox(nodes[i], nodes[i]), i);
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
    if (a.routing_layer != b.routing_layer) {
      if (!insert(edge.from, edge.to, edge.resistance_ohm))
        return false;
      continue;
    }
    std::vector<std::size_t> cuts;
    const auto& index = points.at(a.routing_layer);
    for (auto it = index.qbegin(bgi::intersects(lineBox(a, b))); it != index.qend(); ++it)
      cuts.push_back(it->second);
    std::ranges::sort(cuts, [&](auto x, auto y) -> bool { return key(nodes[x]) < key(nodes[y]); });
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
  std::vector<FastStaRcEdge> tree;
  for (const auto& edge : edges) {
    const auto a = representative(edge.from), b = representative(edge.to);
    if (a != b) {
      tree.push_back(edge);
      parents[b] = a;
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
  const auto removable = [&](std::size_t i) -> bool { return i != root && nodes[i].terminal_node_ids.empty(); };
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
    for (const auto terminal : nodes[i].terminal_node_ids) {
      if (!terminals.insert(terminal).second)
        return false;
    }
    compact[i] = result.rc_nodes.size();
    result.rc_node_id_by_name.emplace(nodes[i].name, compact[i]);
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
  result.root_rc_node_id = compact[root];
  parasitic = std::move(result);
  return true;
}
}  // namespace icts

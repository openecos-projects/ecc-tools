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
#pragma once

#include <algorithm>
#include <array>
#include <boost/container/small_vector.hpp>
#include <boost/functional/hash.hpp>
#include <boost/unordered/unordered_flat_map.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <numeric>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "../../../../third_party/flute3/flute.h"

namespace icts {

using FluteCoordinate = std::pair<Flute::DTYPE, Flute::DTYPE>;
inline constexpr auto kNoFluteNode = std::numeric_limits<std::size_t>::max();

namespace detail {

struct FluteNode
{
  FluteCoordinate point;
  boost::container::small_vector<std::size_t, 4> neighbors;
  std::size_t terminal = kNoFluteNode;
  std::size_t parent = kNoFluteNode;
  std::size_t output_id = kNoFluteNode;
};

struct FluteScratch
{
  std::vector<Flute::DTYPE> x;
  std::vector<Flute::DTYPE> y;
  std::vector<FluteNode> nodes;
  boost::unordered_flat_map<FluteCoordinate, std::size_t, boost::hash<FluteCoordinate>> ids;
  std::vector<std::size_t> pending;
};

inline auto BuildLargeRootedFluteGraph(std::span<const FluteCoordinate> terminals, std::vector<FluteNode>& nodes,
                                       boost::unordered_flat_map<FluteCoordinate, std::size_t, boost::hash<FluteCoordinate>>& ids) -> void
{
  const auto unique_terminals = nodes.size();
  const auto node_id = [&](FluteCoordinate point) {
    const auto [it, inserted] = ids.try_emplace(point, nodes.size());
    if (inserted)
      nodes.push_back({.point = point, .neighbors = {}});
    return it->second;
  };
  constexpr std::size_t kLeafSize = 512U;
  std::vector<std::vector<std::size_t>> buckets;
  std::vector<std::size_t> all(unique_terminals);
  std::iota(all.begin(), all.end(), 0U);
  const auto partition = [&](auto&& self, std::vector<std::size_t> ids_for_partition, bool split_x) -> void {
    if (ids_for_partition.size() <= kLeafSize) {
      buckets.push_back(std::move(ids_for_partition));
      return;
    }
    const auto middle = ids_for_partition.begin() + static_cast<std::ptrdiff_t>(ids_for_partition.size() / 2U);
    std::ranges::nth_element(ids_for_partition, middle, [&](std::size_t a, std::size_t b) {
      return split_x ? nodes[a].point.first < nodes[b].point.first : nodes[a].point.second < nodes[b].point.second;
    });
    std::vector<std::size_t> left(ids_for_partition.begin(), middle);
    std::vector<std::size_t> right(middle, ids_for_partition.end());
    self(self, std::move(left), !split_x);
    self(self, std::move(right), !split_x);
  };
  partition(partition, std::move(all), true);
  const auto add_edge = [&](std::size_t a, std::size_t b) {
    if (a == b)
      return;
    const auto has_edge = [&](std::size_t from, std::size_t to) { return std::ranges::find(nodes[from].neighbors, to) != nodes[from].neighbors.end(); };
    if (!has_edge(a, b))
      nodes[a].neighbors.push_back(b);
    if (!has_edge(b, a))
      nodes[b].neighbors.push_back(a);
  };
  const auto add_rectilinear_edge = [&](FluteCoordinate from, FluteCoordinate to) {
    const auto a = node_id(from);
    const auto b = node_id(to);
    if (from.first != to.first && from.second != to.second) {
      const FluteCoordinate bend{to.first, from.second};
      const auto junction = node_id(bend);
      add_edge(a, junction);
      add_edge(junction, b);
    } else {
      add_edge(a, b);
    }
  };
  std::vector<std::size_t> bucket_roots;
  bucket_roots.reserve(buckets.size());
  const auto source = terminals.front();
  for (const auto& bucket : buckets) {
    std::size_t root = bucket.front();
    for (const auto id : bucket)
      if (std::tie(nodes[id].point.first, nodes[id].point.second) < std::tie(nodes[root].point.first, nodes[root].point.second))
        root = id;
    bucket_roots.push_back(root);
    if (bucket.size() < 2U)
      continue;
    std::vector<Flute::DTYPE> bucket_x;
    std::vector<Flute::DTYPE> bucket_y;
    bucket_x.reserve(bucket.size());
    bucket_y.reserve(bucket.size());
    for (const auto id : bucket) {
      bucket_x.push_back(nodes[id].point.first);
      bucket_y.push_back(nodes[id].point.second);
    }
    Flute::LutLease leaf_lease;
    const auto tree = Flute::flute(static_cast<int>(bucket.size()), bucket_x.data(), bucket_y.data(), 3);
    for (int i = 0; i < 2 * tree.deg - 2; ++i) {
      const auto& from = tree.branch[i];
      const auto& to = tree.branch[from.n];
      add_rectilinear_edge({from.x, from.y}, {to.x, to.y});
    }
    Flute::free_tree(tree);
  }
  // Connect bucket roots with a Prim minimum rectilinear spanning tree.
  std::vector<bool> connected(bucket_roots.size(), false);
  std::vector<std::size_t> parent(bucket_roots.size(), 0U);
  std::vector<std::int64_t> distance(bucket_roots.size(), std::numeric_limits<std::int64_t>::max());
  const auto source_bucket
      = static_cast<std::size_t>(std::ranges::min_element(bucket_roots,
                                                          [&](std::size_t a, std::size_t b) {
                                                            const auto da = std::llabs(static_cast<long long>(nodes[a].point.first) - source.first)
                                                                            + std::llabs(static_cast<long long>(nodes[a].point.second) - source.second);
                                                            const auto db = std::llabs(static_cast<long long>(nodes[b].point.first) - source.first)
                                                                            + std::llabs(static_cast<long long>(nodes[b].point.second) - source.second);
                                                            return da < db;
                                                          })
                                 - bucket_roots.begin());
  distance[source_bucket] = 0;
  for (std::size_t iteration = 0; iteration < bucket_roots.size(); ++iteration) {
    std::size_t next = kNoFluteNode;
    for (std::size_t i = 0; i < bucket_roots.size(); ++i)
      if (!connected[i] && (next == kNoFluteNode || distance[i] < distance[next]))
        next = i;
    if (next == kNoFluteNode)
      break;
    connected[next] = true;
    if (next != source_bucket)
      add_rectilinear_edge(nodes[bucket_roots[parent[next]]].point, nodes[bucket_roots[next]].point);
    for (std::size_t i = 0; i < bucket_roots.size(); ++i) {
      if (connected[i])
        continue;
      const auto cost = std::llabs(static_cast<long long>(nodes[bucket_roots[next]].point.first) - nodes[bucket_roots[i]].point.first)
                        + std::llabs(static_cast<long long>(nodes[bucket_roots[next]].point.second) - nodes[bucket_roots[i]].point.second);
      if (cost < distance[i]) {
        distance[i] = cost;
        parent[i] = next;
      }
    }
  }
}

}  // namespace detail

// The callback receives a coordinate, its original terminal index (if any), and
// the parent's returned ID. Co-located terminals become zero-length leaf edges
// when requested. Signal RC estimation only needs the coordinate tree.
template <typename Visit>
auto VisitRootedFluteTree(std::span<const FluteCoordinate> terminals, bool include_coincident_leaves, const Visit& visit) -> bool
{
  if (terminals.size() < 2U || terminals.size() > static_cast<std::size_t>(std::numeric_limits<int>::max() / 2)) {
    return false;
  }

  thread_local detail::FluteScratch scratch;
  auto& [x, y, nodes, ids, pending] = scratch;
  x.clear();
  y.clear();
  nodes.clear();
  ids.clear();
  pending.clear();
  const auto node_id = [&](FluteCoordinate point) {
    const auto [it, inserted] = ids.try_emplace(point, nodes.size());
    if (inserted) {
      nodes.push_back({.point = point, .neighbors = {}});
    }
    return it->second;
  };
  for (std::size_t i = 0; i < terminals.size(); ++i) {
    const auto [px, py] = terminals[i];
    const auto before = nodes.size();
    auto& node = nodes[node_id(terminals[i])];
    if (nodes.size() != before) {
      x.push_back(px);
      y.push_back(py);
    }
    // Preserve the source at index zero, and use the last terminal as the
    // representative of every other shared location.
    if (node.terminal != 0U) {
      node.terminal = i;
    }
  }
  const auto unique_terminals = nodes.size();
  if (unique_terminals < 2U) {
    return false;
  }

  if (unique_terminals > 1024U) {
    detail::BuildLargeRootedFluteGraph(terminals, nodes, ids);
  }
  if (unique_terminals <= 1024U) {
    Flute::LutLease lease;
    const int accuracy = unique_terminals > 1000U ? 3 : FLUTE_ACCURACY;
    const auto tree = Flute::flute(static_cast<int>(unique_terminals), x.data(), y.data(), accuracy);
    for (int i = 0; i < 2 * tree.deg - 2; ++i) {
      const auto& from = tree.branch[i];
      const auto& to = tree.branch[from.n];
      if (from.x != to.x || from.y != to.y) {
        const auto a = node_id({from.x, from.y});
        const auto b = node_id({to.x, to.y});
        nodes[a].neighbors.push_back(b);
        nodes[b].neighbors.push_back(a);
      }
    }
    Flute::free_tree(tree);
  }

  const auto root = ids.at(terminals.front());
  nodes[root].parent = root;
  pending.push_back(root);
  std::size_t visited = 0;
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    auto& node = nodes[id];
    node.output_id = visit(node.point, node.terminal, id == root ? kNoFluteNode : nodes[node.parent].output_id, nodes[node.parent].point);
    ++visited;
    const auto first_child = pending.size();
    for (const auto child : node.neighbors) {
      auto& next = nodes[child];
      if (next.parent == kNoFluteNode) {
        next.parent = id;
        pending.push_back(child);
      }
      // Preserve the original DFS sibling order by removing the reverse
      // edge with a swap, then scheduling the children in reverse order.
      const auto reverse = std::find(next.neighbors.begin(), next.neighbors.end(), id);
      if (reverse == next.neighbors.end()) {
        return false;
      }
      *reverse = next.neighbors.back();
      next.neighbors.pop_back();
    }
    std::reverse(pending.begin() + first_child, pending.end());
  }
  if (visited != nodes.size()) {
    return false;
  }
  if (include_coincident_leaves && unique_terminals < terminals.size()) {
    for (std::size_t i = 1; i < terminals.size(); ++i) {
      const auto& node = nodes[ids.at(terminals[i])];
      if (node.terminal != i) {
        visit(node.point, i, node.output_id, node.point);
      }
    }
  }
  return true;
}

template <typename Visit>
auto VisitRootedFluteEdges(std::span<const FluteCoordinate> terminals, const Visit& visit) -> bool
{
  const auto count = terminals.size();
  if (count == 3U && terminals[0] != terminals[1] && terminals[0] != terminals[2] && terminals[1] != terminals[2]) {
    // FLUTE emits the three legs of the coordinate-wise median, in its
    // selection-sort order. The rooted traversal removes the root from the junction by
    // swapping in the final neighbor before walking the remaining legs.
    std::array<FluteCoordinate, 3U> ordered{terminals[0], terminals[1], terminals[2]};
    for (auto it = ordered.begin(); it != ordered.end(); ++it) {
      std::iter_swap(it, std::min_element(it, ordered.end(), [](auto lhs, auto rhs) { return lhs.first < rhs.first; }));
    }
    const auto median_x = ordered[1].first;
    for (auto it = ordered.begin(); it != ordered.end(); ++it) {
      std::iter_swap(it, std::min_element(it, ordered.end(), [](auto lhs, auto rhs) { return lhs.second < rhs.second; }));
    }
    const FluteCoordinate junction{median_x, ordered[1].second};
    const auto root = terminals[0];
    if (root == junction) {
      for (const auto& [x, y] : ordered) {
        if (FluteCoordinate{x, y} != root) {
          visit(x, y, root.first, root.second);
        }
      }
      return true;
    }
    visit(junction.first, junction.second, root.first, root.second);
    const auto last = std::remove(ordered.begin(), ordered.end(), junction);
    const auto root_it = std::find(ordered.begin(), last, root);
    *root_it = *std::prev(last);
    for (auto it = ordered.begin(); it != std::prev(last); ++it) {
      visit(it->first, it->second, junction.first, junction.second);
    }
    return true;
  }
  return VisitRootedFluteTree(terminals, false, [&](FluteCoordinate point, std::size_t, std::size_t parent, FluteCoordinate parent_point) {
    if (parent != kNoFluteNode) {
      visit(point.first, point.second, parent_point.first, parent_point.second);
    }
    return std::size_t{0};
  });
}

}  // namespace icts

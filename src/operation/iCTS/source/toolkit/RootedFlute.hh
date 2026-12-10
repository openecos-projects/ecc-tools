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
#include <limits>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include "flute3/flute.h"

namespace icts {

using FluteCoordinate = std::pair<Flute::DTYPE, Flute::DTYPE>;
inline constexpr auto kNoFluteNode = std::numeric_limits<std::size_t>::max();

inline void InitializeFlute()
{
  static std::once_flag initialized;
  std::call_once(initialized, Flute::readLUT);
}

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
    x.push_back(px);
    y.push_back(py);
    auto& node = nodes[node_id(terminals[i])];
    // Preserve the source at index zero, and use the last terminal as the
    // representative of every other shared location.
    if (node.terminal != 0U) {
      node.terminal = i;
    }
  }
  const auto unique_terminals = nodes.size();
  InitializeFlute();
  const auto tree = Flute::flute(static_cast<int>(terminals.size()), x.data(), y.data(), FLUTE_ACCURACY);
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

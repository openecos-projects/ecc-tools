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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <vector>

namespace ircx::pattern_cap {

inline constexpr std::size_t kNoFiniteNeighbor = std::numeric_limits<std::size_t>::max();

struct FiniteItem
{
  std::int64_t lo, hi;
  std::size_t id, owner, layer;
  std::int64_t x0, x1;
  double gap, height;
};

struct FiniteRun
{
  std::int64_t lo, hi;
  std::size_t id, count;
  bool operator==(const FiniteRun&) const = default;
};

inline std::vector<FiniteRun> finiteRuns(std::int64_t lo, std::int64_t hi, const std::vector<FiniteItem>& items)
{
  if (lo >= hi) return {};
  std::map<std::int64_t, std::vector<std::pair<std::size_t, bool>>> events;
  events[lo];
  events[hi];
  for (std::size_t i = 0; i < items.size(); ++i) {
    const auto a = std::max(lo, items[i].lo);
    const auto b = std::min(hi, items[i].hi);
    if (a < b) {
      events[a].emplace_back(i, true);
      events[b].emplace_back(i, false);
    }
  }
  auto less = [&](auto a, auto b) {
    const auto& x = items[a];
    const auto& y = items[b];
    return std::tie(x.gap, x.height, x.id) < std::tie(y.gap, y.height, y.id);
  };
  std::set<std::size_t, decltype(less)> active(less);
  using Shape = std::tuple<std::size_t, std::size_t, std::int64_t, std::int64_t>;
  std::map<Shape, std::size_t> physical;
  std::vector<FiniteRun> out;
  for (auto it = events.begin(); it != events.end(); ++it) {
    for (auto [i, add] : it->second) {
      const auto& v = items[i];
      const Shape shape{v.layer, v.owner, v.x0, v.x1};
      if (add) {
        active.insert(i);
        ++physical[shape];
      } else {
        active.erase(i);
        auto old = physical.find(shape);
        if (--old->second == 0) physical.erase(old);
      }
    }
    const auto next = std::next(it);
    if (next == events.end()) break;
    FiniteRun r{it->first, next->first, active.empty() ? kNoFiniteNeighbor : items[*active.begin()].id,
                physical.size()};
    if (!out.empty() && out.back().hi == r.lo && out.back().id == r.id && out.back().count == r.count) {
      out.back().hi = r.hi;
    } else {
      out.push_back(r);
    }
  }
  return out;
}

}  // namespace ircx::pattern_cap

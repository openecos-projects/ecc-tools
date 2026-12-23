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
#include <vector>

namespace ircx::pattern_cap {

struct RankedItem
{
  std::int64_t lo, hi;
  std::size_t id, owner;
  std::int64_t x0, x1;
};

struct RankedRun
{
  std::int64_t lo, hi;
  std::vector<std::size_t> ids;
};

inline std::vector<RankedRun> rankedRuns(std::int64_t lo, std::int64_t hi,
                                         const std::vector<RankedItem>& nearest_first, std::size_t rank)
{
  if (rank == 1) {
    constexpr std::size_t kEmpty = std::numeric_limits<std::size_t>::max();
    struct R1
    {
      std::int64_t lo, hi;
      std::size_t id;
    };
    std::vector<R1> runs;
    runs.reserve(8);
    runs.push_back({lo, hi, kEmpty});
    std::vector<R1> next;
    std::size_t unfilled = 1;
    for (const auto& item : nearest_first) {
      if (unfilled == 0) break;
      next.clear();
      next.reserve(runs.size() + 2);
      unfilled = 0;
      for (const auto& r : runs) {
        if (r.id != kEmpty) {
          next.push_back(r);
          continue;
        }
        const auto a = std::max(r.lo, item.lo);
        const auto b = std::min(r.hi, item.hi);
        if (a >= b) {
          next.push_back(r);
          ++unfilled;
          continue;
        }
        if (r.lo < a) {
          next.push_back({r.lo, a, kEmpty});
          ++unfilled;
        }
        next.push_back({a, b, item.id});
        if (b < r.hi) {
          next.push_back({b, r.hi, kEmpty});
          ++unfilled;
        }
      }
      runs.swap(next);
    }
    std::vector<RankedRun> merged;
    merged.reserve(runs.size());
    for (const auto& r : runs) {
      if (!merged.empty() && merged.back().hi == r.lo &&
          ((r.id == kEmpty && merged.back().ids.empty()) ||
           (r.id != kEmpty && merged.back().ids.size() == 1 && merged.back().ids[0] == r.id))) {
        merged.back().hi = r.hi;
      } else {
        RankedRun rr{r.lo, r.hi, {}};
        if (r.id != kEmpty) rr.ids.push_back(r.id);
        merged.push_back(std::move(rr));
      }
    }
    return merged;
  }

  std::vector<RankedRun> runs{{lo, hi, {}}};
  std::map<std::size_t, RankedItem> seen;
  for (const auto& item : nearest_first) {
    seen.emplace(item.id, item);
    std::vector<RankedRun> next;
    for (const auto& r : runs) {
      const auto a = std::max(r.lo, item.lo);
      const auto b = std::min(r.hi, item.hi);
      bool duplicate = false;
      for (auto id : r.ids) {
        const auto& old = seen.at(id);
        duplicate |= (old.owner == item.owner && old.x0 == item.x0 && old.x1 == item.x1);
      }
      if (a >= b || r.ids.size() >= rank || duplicate) {
        next.push_back(r);
        continue;
      }
      if (r.lo < a) next.push_back({r.lo, a, r.ids});
      auto ids = r.ids;
      ids.push_back(item.id);
      next.push_back({a, b, std::move(ids)});
      if (b < r.hi) next.push_back({b, r.hi, r.ids});
    }
    runs = std::move(next);
    if (std::all_of(runs.begin(), runs.end(), [&](const auto& r) { return r.ids.size() == rank; })) break;
  }
  std::vector<RankedRun> merged;
  for (auto& r : runs) {
    if (!merged.empty() && merged.back().hi == r.lo && merged.back().ids == r.ids) {
      merged.back().hi = r.hi;
    } else {
      merged.push_back(std::move(r));
    }
  }
  return merged;
}

}  // namespace ircx::pattern_cap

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
#include <vector>

namespace ircx::pattern_cap {

struct RankedItem
{
  std::int64_t lo, hi;
  std::size_t id;
  std::int64_t x0, x1;
};

inline constexpr auto kNoNeighbor = std::numeric_limits<std::size_t>::max();

struct RankedRun
{
  std::int64_t lo, hi;
  std::size_t id;
};

inline std::vector<RankedRun> rankedRuns(std::int64_t lo, std::int64_t hi, const std::vector<RankedItem>& nearest_first)
{
  std::vector<RankedRun> runs;
  runs.reserve(8);
  runs.push_back({lo, hi, kNoNeighbor});
  std::vector<RankedRun> next;
  std::size_t unfilled = 1;
  for (const auto& item : nearest_first) {
    if (unfilled == 0) break;
    next.clear();
    next.reserve(runs.size() + 2);
    unfilled = 0;
    for (const auto& r : runs) {
      if (r.id != kNoNeighbor) {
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
        next.push_back({r.lo, a, kNoNeighbor});
        ++unfilled;
      }
      next.push_back({a, b, item.id});
      if (b < r.hi) {
        next.push_back({b, r.hi, kNoNeighbor});
        ++unfilled;
      }
    }
    runs.swap(next);
  }
  std::vector<RankedRun> merged;
  merged.reserve(runs.size());
  for (const auto& run : runs) {
    if (!merged.empty() && merged.back().hi == run.lo && merged.back().id == run.id) {
      merged.back().hi = run.hi;
    } else {
      merged.push_back(run);
    }
  }
  return merged;
}

}  // namespace ircx::pattern_cap

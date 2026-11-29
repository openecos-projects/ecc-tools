// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <cstdint>
#include <ranges>

namespace imj {

// Masters enter the planner in LEF declaration order or the explicit
// -filler order. Keep the same ordering rule for both database projections.
template <std::ranges::random_access_range Masters, typename SiteCount>
void sortFillerMasters(Masters& masters, SiteCount sites)
{
  std::ranges::sort(masters, std::ranges::greater{}, sites);
}

template <std::ranges::forward_range Masters, typename SiteCount>
auto chooseFillerMaster(Masters& masters, int32_t free_sites, int32_t min_sites, SiteCount sites)
{
  return std::ranges::find_if(masters, [&](const auto& master) {
    const int32_t width = sites(master);
    const int32_t remaining = free_sites - width;
    return width > 0 && (remaining == 0 || remaining >= min_sites);
  });
}

}  // namespace imj

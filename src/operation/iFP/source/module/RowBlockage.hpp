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

#include "DataManager.hpp"
#include "Utility.hpp"

namespace ifp {

using RowIntervals = std::vector<std::pair<int32_t, int32_t>>;

inline RowIntervals rowBlockages(const Row& row, const std::vector<PlanarRect>& halos)
{
  const Database& database = FPDM.getDatabase();
  const int64_t step = database.get_site_map().at(row.get_site_name()).get_width();
  if (step <= 0) {
    FPLOG.error(Loc::current(), "Invalid site width on row '", row.get_name(), "'.");
  }
  int64_t margin = 0;
  for (const auto& rail : FPDM.getConfig().pg_rail_list) {
    const int32_t width = FPUTIL.transMicronToDBU(rail.get_width_micron(), database.get_micron_dbu());
    if (width > 0) {
      margin = std::max<int64_t>(margin, width / 2 + 1);
    }
  }

  const int64_t origin = row.get_site_origin_x();
  auto floor_site = [=](int64_t x) { return x - ((x - origin) % step + step) % step; };
  RowIntervals blocked;
  for (const auto& halo : halos) {
    if (row.get_ur_y() + margin <= halo.get_ll_y() || halo.get_ur_y() <= row.get_ll_y() - margin) {
      continue;
    }
    const auto start = std::max<int64_t>(row.get_ll_x(), floor_site(halo.get_ll_x()));
    const auto end = std::min<int64_t>(row.get_ur_x(), floor_site(halo.get_ur_x() + step - 1));
    if (start < end) {
      blocked.emplace_back(start, end);
    }
  }
  return blocked;
}

inline RowIntervals freeIntervals(int32_t start, int32_t end, RowIntervals blocked)
{
  std::sort(blocked.begin(), blocked.end());
  RowIntervals free;
  for (const auto& [lo, hi] : blocked) {
    if (start < lo) {
      free.emplace_back(start, lo);
    }
    start = std::max(start, hi);
  }
  if (start < end) {
    free.emplace_back(start, end);
  }
  return free;
}

}  // namespace ifp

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
#include <cassert>
#include <vector>

#include "AccessPoint.hpp"

namespace {

irt::AccessPoint makeAccessPoint(int32_t x, int32_t y, double init_cost)
{
  irt::AccessPoint access_point(0, irt::LayerCoord(x, y, 0));
  access_point.set_init_cost(init_cost);
  return access_point;
}

}  // namespace

int main()
{
  const std::vector<irt::AccessPoint> on_track{makeAccessPoint(300, 700, 0.0)};

  // An on-track primary keeps its on-track alternates.
  const auto kept = irt::selectTieredOnTrackCandidateAccessPoints(makeAccessPoint(300, 500, 0.0), on_track, {});
  assert(kept.candidates.size() == 2 && kept.early_count == 2);

  // An off-track primary is a deliberate choice of pin access and must stay the only option.
  const auto dropped = irt::selectTieredOnTrackCandidateAccessPoints(makeAccessPoint(290, 700, 500.0), on_track, on_track);
  assert(dropped.candidates.empty() && dropped.early_count == 0);
  return 0;
}

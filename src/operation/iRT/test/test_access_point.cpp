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

irt::AccessPoint makeAccessPoint(int32_t x, int32_t y, double init_cost, irt::PALandingTier tier = irt::PALandingTier::kEnclosureInPin,
                                 std::vector<irt::ViaMasterIdx> vias = {})
{
  irt::AccessPoint access_point(0, irt::LayerCoord(x, y, 0));
  access_point.set_init_cost(init_cost);
  access_point.set_landing_tier(tier);
  access_point.set_candidate_via_list(std::move(vias));
  return access_point;
}

}  // namespace

int main()
{
  const std::vector<irt::AccessPoint> on_track{makeAccessPoint(300, 700, 0.0, irt::PALandingTier::kCutInPin)};

  // An on-track primary keeps its on-track alternates and propagates their landing tier.
  const auto kept = irt::selectTieredOnTrackCandidateAccessPoints(makeAccessPoint(300, 500, 0.0), on_track, {});
  assert(kept.candidates.size() == 2 && kept.early_count == 2);
  assert(kept.candidates[0].get_landing_tier() == irt::PALandingTier::kEnclosureInPin);
  assert(kept.candidates[1].get_landing_tier() == irt::PALandingTier::kCutInPin);

  // Duplicate coordinates keep the winning master's tier and preserve first-entry order on tied master ranks.
  const std::vector<irt::AccessPoint> duplicate_coords{
      makeAccessPoint(300, 700, 0.0, irt::PALandingTier::kCutInPin, {irt::ViaMasterIdx(0, 1)}),
      makeAccessPoint(300, 700, 0.0, irt::PALandingTier::kEnclosureInPin, {irt::ViaMasterIdx(0, 0)}),
      makeAccessPoint(300, 900, 0.0, irt::PALandingTier::kCutInPin, {irt::ViaMasterIdx(0, 0)}),
      makeAccessPoint(300, 900, 0.0, irt::PALandingTier::kEnclosureInPin, {irt::ViaMasterIdx(0, 0)}),
  };
  std::vector<irt::AccessPoint> selected{makeAccessPoint(300, 500, 0.0)};
  irt::appendOnTrackAlternates(selected.front(), duplicate_coords, 4, 0, 1, false, selected);
  assert(selected.size() == 3);
  assert(selected[1].get_real_coord() == irt::PlanarCoord(300, 900));
  assert(selected[1].get_landing_tier() == irt::PALandingTier::kCutInPin);
  assert(selected[1].get_candidate_via_list() == std::vector<irt::ViaMasterIdx>({irt::ViaMasterIdx(0, 0)}));
  assert(selected[2].get_real_coord() == irt::PlanarCoord(300, 700));
  assert(selected[2].get_landing_tier() == irt::PALandingTier::kEnclosureInPin);
  assert(selected[2].get_candidate_via_list() == std::vector<irt::ViaMasterIdx>({irt::ViaMasterIdx(0, 0)}));

  // An off-track primary is a deliberate choice of pin access and must stay the only option.
  const auto dropped = irt::selectTieredOnTrackCandidateAccessPoints(makeAccessPoint(290, 700, 500.0), on_track, on_track);
  assert(dropped.candidates.empty() && dropped.early_count == 0);

  // Micro-shifted cut insets stay non-negative (via center inside pin) while
  // granting enough freedom to clear via-enclosure overhang past a tight cut.
  const auto relaxed = irt::computeCutMicroShiftInsets({45, 45, 45, 45}, irt::PlanarRect(-50, -85, 50, 85), 5);
  assert(relaxed[0] == 23 && relaxed[2] == 23);
  assert(relaxed[1] == 5 && relaxed[3] == 5);
  const auto clamped = irt::computeCutMicroShiftInsets({10, 10, 10, 10}, irt::PlanarRect(-30, -12, 30, 12), 5);
  assert(clamped[0] == 0 && clamped[2] == 0);
  assert(clamped[1] == 5 && clamped[3] == 5);
  return 0;
}

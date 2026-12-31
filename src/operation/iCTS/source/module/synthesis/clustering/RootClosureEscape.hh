// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <optional>
#include <span>
#include <vector>

#include "ClusterSynthesizer.hh"
#include "RootClosureGeometry.hh"
#include "SafeCorridor.hh"
#include "geometry/Point.hh"
#include "geometry/Rect.hh"
#include "synthesis/model/RouteEstimator.hh"
#include "synthesis/model/StageTimingModel.hh"

namespace icts::clustering {

struct MacroEscapeConstraints
{
  std::optional<Rect<int>> placement_region;
  std::span<const Point<int>> blocked_path;
  double clearance_dbu = 0.0;
};

auto macroEscapeObstacles(const CellPlacementEnvironment& placement, const StageTimingModel& timing) -> std::vector<Rect<int>>;
auto macroEscapeCorners(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const Rect<int>> obstacles, const Point<int>& origin,
                        const Point<int>& toward, const MacroEscapeConstraints& constraints) -> std::vector<Point<int>>;

}  // namespace icts::clustering

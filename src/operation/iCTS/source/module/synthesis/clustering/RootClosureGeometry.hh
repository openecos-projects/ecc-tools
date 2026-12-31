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
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#pragma once

#include <optional>

#include "geometry/Point.hh"
#include "geometry/Rect.hh"

namespace icts::clustering {

auto TargetInPlacementRegion(const std::optional<Rect<int>>& region, const Point<int>& target) -> bool;
auto SegmentIntersectsBox(const Point<int>& a, const Point<int>& b, const Rect<int>& box) -> bool;

}  // namespace icts::clustering

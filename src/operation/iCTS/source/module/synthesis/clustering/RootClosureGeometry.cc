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

#include "RootClosureGeometry.hh"

#include <algorithm>

namespace icts::clustering {

auto TargetInPlacementRegion(const std::optional<Rect<int>>& region, const Point<int>& target) -> bool
{
  return !region.has_value() || region->contains(target);
}

auto SegmentIntersectsBox(const Point<int>& a, const Point<int>& b, const Rect<int>& box) -> bool
{
  const int min_x = std::min(a.get_x(), b.get_x());
  const int max_x = std::max(a.get_x(), b.get_x());
  const int min_y = std::min(a.get_y(), b.get_y());
  const int max_y = std::max(a.get_y(), b.get_y());
  return max_x >= box.get_min_x() && min_x <= box.get_max_x() && max_y >= box.get_min_y() && min_y <= box.get_max_y();
}

}  // namespace icts::clustering

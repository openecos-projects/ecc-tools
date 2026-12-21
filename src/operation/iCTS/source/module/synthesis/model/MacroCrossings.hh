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
/**
 * @file MacroCrossings.hh
 * @brief Fixed-work macro detour lower bounds for approximate assignment costs.
 */

#pragma once

#include <memory>
#include <span>

#include "Point.hh"
#include "wire/ClockWireTechnology.hh"

namespace icts {

class MacroCrossings
{
 public:
  struct Crossing
  {
    double detour_dbu = 0.0;
    Point<int> source_corner;
  };

  enum class Geometry
  {
    kSlabs,
    kRectangles
  };
  MacroCrossings(std::span<const ClockWireRect> boxes, bool across_x, Geometry geometry = Geometry::kSlabs);
  ~MacroCrossings();

  [[nodiscard]] auto crossing(const Point<int>& from, const Point<int>& to) const -> Crossing;
  [[nodiscard]] auto interiorLengthDbu(const Point<int>& from, const Point<int>& to) const -> double;
  [[nodiscard]] auto intersects(const Point<int>& lower, const Point<int>& upper) const -> bool;

 private:
  struct Index;
  std::unique_ptr<const Index> _index;
  bool _across_x;
};

}  // namespace icts

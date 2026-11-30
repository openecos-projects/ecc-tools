// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace irt {

struct EarlyRouteCongestionGrid
{
  int32_t gcell_x = 0;
  int32_t gcell_y = 0;
  std::array<int32_t, 4> die_bounds{};
  std::vector<int32_t> x_boundaries;
  std::vector<int32_t> y_boundaries;

  // Row-major, starting at the lower-left gcell. Each entry sums the
  // outgoing horizontal and vertical planar edges. Boundary edges absent
  // from the router contribute zero. Overflow is the sum of raw edge overflow.
  std::vector<int32_t> supply;
  std::vector<int32_t> demand;
  std::vector<int32_t> overflow;

  // Optional 3D routing metrics, using the same preferred-layer overflow
  // filter and gcell-center wire length as the legacy EGR reports.
  int64_t wire_length_dbu = 0;
  std::vector<int32_t> reported_horizontal_overflow;
  std::vector<int32_t> reported_vertical_overflow;
};

}  // namespace irt

// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstdint>
#include <stdexcept>
#include <utility>

#include "design/routing/component/RoutingComponents.h"

namespace eccdb {
namespace detail {

[[nodiscard]] inline std::pair<uint32_t, uint32_t> routeViaArrayDimensions(const DesignWireVia& via)
{
  if ((via.flags & DesignWireViaFlag::kHasArray) == 0u) return {1, 1};
  if (via.rows == 0u || via.columns == 0u)
    throw std::invalid_argument("route via array dimensions are invalid");
  return {via.rows, via.columns};
}

}  // namespace detail

// Indices are zero-based. Widen before multiplying the step or adding the
// anchor, and narrow only after the complete placed origin has been checked.
[[nodiscard]] inline Point routeViaArrayOrigin(const DesignRouteVia& route, uint32_t row, uint32_t column)
{
  const auto [rows, columns] = detail::routeViaArrayDimensions(route.via);
  if (row >= rows || column >= columns)
    throw std::out_of_range("route via array index is outside its dimensions");
  return checkedDbuPoint(int64_t{route.origin.position.x} + int64_t{column} * route.via.step_x,
                         int64_t{route.origin.position.y} + int64_t{row} * route.via.step_y);
}

// Full expansion keeps row-major source order. An array envelope visits only
// its first and last origins, including two equal visits for a 1 x 1 array.
// A non-array always visits its anchor once. The visitor borrows the source.
template <class Visitor>
void forEachRouteViaOrigin(const DesignRouteVia& route, Visitor&& visit, bool envelope = false)
{
  const auto [rows, columns] = detail::routeViaArrayDimensions(route.via);
  if (envelope && (route.via.flags & DesignWireViaFlag::kHasArray) != 0u) {
    visit(routeViaArrayOrigin(route, 0, 0));
    visit(routeViaArrayOrigin(route, rows - 1, columns - 1));
    return;
  }
  for (uint32_t row = 0; row < rows; ++row) {
    for (uint32_t column = 0; column < columns; ++column) {
      visit(routeViaArrayOrigin(route, row, column));
    }
  }
}

}  // namespace eccdb

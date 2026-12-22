// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/floorplan/BoundaryValidation.h"

#include <cstddef>
#include <stdexcept>
#include <string>

#include "common/Polygon.h"

namespace eccdb {

void validateDesignOrthogonalBoundary(std::span<const Point> boundary, std::string_view object_name)
{
  const auto invalid = [&](std::string_view reason) { throw std::invalid_argument(std::string(object_name) + " " + std::string(reason)); };
  if (boundary.size() == 2u) {
    if (boundary[0].x > boundary[1].x || boundary[0].y > boundary[1].y) {
      invalid("rectangle must have ordered corners");
    }
    return;
  }
  if (boundary.size() < 4u || boundary.front() == boundary.back()) {
    invalid("polygon requires at least four non-repeated vertices");
  }

  for (std::size_t index = 0; index < boundary.size(); ++index) {
    const auto current = boundary[index];
    const auto next = boundary[(index + 1u) % boundary.size()];
    const auto after_next = boundary[(index + 2u) % boundary.size()];
    if (current == next || (current.x != next.x && current.y != next.y)) {
      invalid("polygon edges must be non-zero and Manhattan");
    }
    const bool current_vertical = current.x == next.x;
    const bool next_vertical = next.x == after_next.x;
    if (current_vertical == next_vertical) {
      invalid("polygon must alternate horizontal and vertical edges");
    }
  }
  try {
    validatePolygon(boundary);
  } catch (const PolygonValidationError& error) {
    invalid(error.what());
  }
}

}  // namespace eccdb

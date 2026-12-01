// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <optional>

#include "service/geometry/PhysicalDesignService.h"

namespace eccdb::adapters {

template <typename Visit>
std::optional<Point> pinCenter(Visit&& visit)
{
  std::optional<Rect> bounds;
  const auto add = [&](Rect box) { bounds = bounds ? bounds->united(box) : box; };
  visit(PhysicalGeometryVisitor{[&](const auto& shape) { add(shape.rectangle); },
                                [&](const auto& polygon) {
                                  for (auto p : polygon.points)
                                    add({p.x, p.y, p.x, p.y});
                                },
                                {}});
  return bounds ? std::optional{bounds->center()} : std::nullopt;
}

}  // namespace eccdb::adapters

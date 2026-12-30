// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <stdexcept>

#include "tech/via_master/ViaCutPattern.h"
#include "design/routing/via/ViaComponents.h"

namespace eccdb::detail {

[[nodiscard]] inline bool hasValidGeneratedViaDimensions(const DesignGeneratedVia& via) noexcept
{
  return via.row_count && via.column_count && via.cut_size_x > 0 && via.cut_size_y > 0
      && via.cut_spacing_x >= 0 && via.cut_spacing_y >= 0 && via.bottom_enclosure_x >= 0
      && via.bottom_enclosure_y >= 0 && via.top_enclosure_x >= 0 && via.top_enclosure_y >= 0;
}

// The same centered array feeds exact cut traversal and the layer envelopes.
// A route VIA placement array applies its translation separately.
template <class Visitor>
void visitGeneratedViaRectangles(const DesignGeneratedVia& via, bool cut_envelope, Visitor&& visitor)
{
  if (!hasValidGeneratedViaDimensions(via))
    throw std::invalid_argument("generated design VIA dimensions are invalid");

  const Point origin = (via.flags & DesignGeneratedViaFlag::kHasOrigin) ? via.origin : Point{};
  const bool has_offset = (via.flags & DesignGeneratedViaFlag::kHasOffset) != 0;
  const ViaArrayGeometry array(origin, via.row_count, via.column_count, {via.cut_size_x, via.cut_size_y},
                               {via.cut_spacing_x, via.cut_spacing_y});
  visitor(TechLayerId{via.bottom_layer.entity()},
          array.enclosure({via.bottom_enclosure_x, via.bottom_enclosure_y}, has_offset ? via.bottom_offset : Point{}));
  const TechLayerId cut_layer{via.cut_layer.entity()};
  visitViaCuts(array, via.row_count, via.column_count, via.cut_pattern, cut_envelope,
               [&](Rect cut) { visitor(cut_layer, cut); });
  visitor(TechLayerId{via.top_layer.entity()},
          array.enclosure({via.top_enclosure_x, via.top_enclosure_y}, has_offset ? via.top_offset : Point{}));
}

}  // namespace eccdb::detail

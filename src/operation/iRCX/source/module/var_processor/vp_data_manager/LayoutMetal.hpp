#pragma once

#include <map>
#include <vector>

#include "LayoutData.hpp"
#include "MetalDensity.hpp"
#include "ircx/itf/Conductor.hpp"

namespace ircx {
using LayerMetalShapes = std::map<int32_t, std::vector<DensityRect>>;

// Preserve individual physical rectangles; a topology node's bounding box is
// not a metal shape. Coordinates are converted from database units once here.
process::Result<LayerMetalShapes> collectLayoutMetal(LayoutData& layout, double scale);
// Etch the exposed sides of the rectangular metal union before indexing its area.
process::Result<MetalDensity> buildFabricatedMetalDensity(std::span<const DensityRect> metal, const itf::Conductor& conductor, itf::EffectDomain effect);
}  // namespace ircx

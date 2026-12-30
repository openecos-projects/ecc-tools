#pragma once

#include "MetalDensity.hpp"
#include "ircx/process/Geometry.hpp"

namespace ircx {
// Attach exact density functions to the etch snapshot without rerunning etch.
// A missing required snapshot remains a checked process-evaluation error.
process::Result<std::vector<process::EffectiveWireSegment>> finalizeDensityGeometry(const process::WireGeometryInput& wire, std::span<const process::EffectiveWireSegment> etched,
                                                                         bool horizontal, const MetalDensity* drawn, const MetalDensity* fabricated,
                                                                         itf::EffectDomain effect);
}  // namespace ircx

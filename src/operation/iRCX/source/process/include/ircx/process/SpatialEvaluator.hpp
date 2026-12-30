#pragma once

#include "ircx/process/Geometry.hpp"
#include "ircx/process/Result.hpp"

namespace ircx::process {
Result<EffectiveWireGeometry> evaluateSegmentGeometry(const itf::Conductor& conductor, const WireGeometryQuery& drawn, const EffectiveWireSegment& segment,
                                                      double position, itf::EffectDomain effect);

// Validate a whole segment and partition it at thickness extrema and clipping
// boundaries. Thickness is monotone between the returned physical positions.
Result<std::vector<double>> segmentGeometryBreakpoints(const itf::Conductor& conductor, const WireGeometryQuery& drawn, const EffectiveWireSegment& segment,
                                                       itf::EffectDomain effect, const std::vector<double>& thickness_levels = {});

// Integrate resistance over a subset of the segment, in physical micrometres.
// Density clipping, thickness bounds and resistivity interpolation occur at
// the integration points, after the ordered etch snapshot has been finalized.
Result<double> integrateWireResistance(const itf::Conductor& conductor, const WireGeometryQuery& drawn, const EffectiveWireSegment& segment, double start,
                                       double end, double temperature, double nominal_temperature,
                                       std::optional<itf::WireResistanceModel> selection = std::nullopt);
}  // namespace ircx::process

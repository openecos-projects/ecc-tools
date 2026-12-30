#pragma once

#include "ircx/process/Geometry.hpp"
#include "ircx/process/Result.hpp"

namespace ircx::process {

// Width and density bases are resolved by the reader. No layout search, unit
// scaling, or etch takes place here; a missing required density is an error.
// Finite values receive only explicit bounds. Consumers validate physical
// cross sections before using the result in resistance or capacitance.
Result<double> evaluatePolynomialThickness(const itf::ThicknessPolynomial& model, double nominal_thickness, const WireGeometryQuery& drawn,
                                           const EffectiveWireGeometry& etched);

// True when the coefficient table selected at this width depends on density.
bool polynomialNeedsDensity(const itf::ThicknessPolynomial& model, double width);

// Sorted raw-density endpoints, extrema and clipping crossings for a fixed
// width. Additional thickness levels may be interpolation knots of a consumer.
// Every returned point has a valid thickness, including interior extrema.
Result<std::vector<double>> thicknessDensityBreakpoints(const itf::ThicknessPolynomial& model, double nominal_thickness, const WireGeometryQuery& drawn,
                                                        const EffectiveWireGeometry& etched, double density_start, double density_end,
                                                        const std::vector<double>& thickness_levels = {});

// Absolute second derivative with respect to u in [0,1], where density is
// linear between the supplied endpoints. The caller splits clipping crossings.
Result<double> thicknessCurvatureBound(const itf::ThicknessPolynomial& model, double nominal_thickness, const WireGeometryQuery& drawn,
                                       const EffectiveWireGeometry& etched, double density_start, double density_end);

// Thickness variation changes the top surface; the bottom elevation remains at
// the process stack's reference. Tangent is applied to the final thickness.
Result<EffectiveWireGeometry> finalizeWireGeometry(const itf::Conductor& conductor, const WireGeometryQuery& drawn, EffectiveWireGeometry etched,
                                                   itf::EffectDomain effect);

}  // namespace ircx::process

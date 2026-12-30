#pragma once

#include <span>

#include "ProcessGeometry.hpp"
#include "ProcessVia.hpp"
#include "ProcessThicknessEvaluator.hpp"

namespace ircx {
// Neighbors refer to inputs in this batch. Each table stage reads a complete
// snapshot; span boundaries propagate from neighbors before the next stage.
ProcessResult<WireGeometryProfiles> evaluateWireGeometryProfiles(std::span<const WireGeometryInput> wires, ProcessEffectType effect);
enum class EtchDimensions { kPlanar, kCrossSection };
// Physical profiles reject new intersections between different nets.
// Cross sections require subsequent thickness and sidewall finalization.
ProcessResult<WireGeometryProfiles> evaluateWireEtchProfiles(std::span<const WireGeometryInput> wires, ProcessEffectType effect,
                                                             EtchDimensions dimensions = EtchDimensions::kCrossSection);
// Grid profiles retain signed gaps for the two facing wall lookups. Check
// the span's neighbor indices to distinguish a closed gap from an absent wire.
ProcessResult<WireGeometryProfiles> evaluateCapacitanceGridProfiles(std::span<const WireGeometryInput> wires);
// Resistance profiles clamp etch-closed sub-SMIN spacing gaps to contact (0.0)
// so designs with minor drawn spacing waivers remain extractable while preserving
// strict width validity checks.
ProcessResult<WireGeometryProfiles> evaluateResistanceEtchProfiles(std::span<const WireGeometryInput> wires);
ProcessResult<void, std::string> validateWireGeometryProfiles(std::span<const WireGeometryInput> wires, const WireGeometryProfiles& profiles, ProcessEffectType effect);
// A standalone query represents fixed neighboring sidewalls. Use the profile
// evaluator when multiple wires undergo the same sequence of process steps.
ProcessResult<EffectiveWireGeometry> evaluateWireGeometry(const ProcessConductor& conductor, const WireGeometryQuery& query, ProcessEffectType effect);
// Consumes finalized geometry; does not scale or etch it a second time.
ProcessResult<double> evaluateWireResistanceFromGeometry(const ProcessConductor& conductor, const WireGeometryQuery& drawn,
    const EffectiveWireGeometry& geometry, double length, double temperature, double nominal_temperature,
    std::optional<WireResistanceModel> selection = std::nullopt);
ProcessResult<double> evaluateWireResistance(const ProcessConductor& conductor, const WireGeometryQuery& query, double length, double temperature,
                                             double nominal_temperature);
ProcessResult<double> evaluateViaResistance(const ProcessVia& via, double width, double length, double temperature, double nominal_temperature);
}  // namespace ircx

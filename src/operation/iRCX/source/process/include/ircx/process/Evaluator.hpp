#pragma once

#include <span>

#include "ircx/itf/Via.hpp"
#include "ircx/process/Geometry.hpp"
#include "ircx/process/ThicknessEvaluator.hpp"

namespace ircx::process {

Result<double> queryViaResistance(const itf::Via& via, double area);
Result<itf::ViaEtch> queryViaEtch(const itf::Via& via, itf::EffectDomain effect, double width, double length);
void queryConductorTmprCoeff(const itf::Conductor& conductor, double width, double& crt1, double& crt2);
void queryViaTmprCoeff(const itf::Via& via, double area, double& crt1, double& crt2);

const itf::EvaluationIssue* findEvaluationIssue(std::span<const itf::EvaluationIssue> issues, itf::EffectDomain effect);

// Neighbors refer to inputs in this batch. Each table stage reads a complete
// snapshot; span boundaries propagate from neighbors before the next stage.
Result<WireGeometryProfiles> evaluateWireGeometryProfiles(std::span<const WireGeometryInput> wires, itf::EffectDomain effect);
enum class EtchDimensions
{
  kPlanar,
  kCrossSection
};
// Physical profiles reject new intersections between different nets.
// Cross sections require subsequent thickness and sidewall finalization.
Result<WireGeometryProfiles> evaluateWireEtchProfiles(std::span<const WireGeometryInput> wires, itf::EffectDomain effect,
                                                      EtchDimensions dimensions = EtchDimensions::kCrossSection);
// Resistance profiles clamp etch-closed sub-SMIN spacing gaps to contact (0.0)
// so designs with minor drawn spacing waivers remain extractable while preserving
// strict width validity checks.
Result<WireGeometryProfiles> evaluateResistanceEtchProfiles(std::span<const WireGeometryInput> wires);
Result<void, std::string> validateWireGeometryProfiles(std::span<const WireGeometryInput> wires, const WireGeometryProfiles& profiles,
                                                       itf::EffectDomain effect);
// A standalone query represents fixed neighboring sidewalls. Use the profile
// evaluator when multiple wires undergo the same sequence of process steps.
Result<EffectiveWireGeometry> evaluateWireGeometry(const itf::Conductor& conductor, const WireGeometryQuery& query, itf::EffectDomain effect);
// Consumes finalized geometry; does not scale or etch it a second time.
Result<double> evaluateWireResistanceFromGeometry(const itf::Conductor& conductor, const WireGeometryQuery& drawn, const EffectiveWireGeometry& geometry,
                                                  double length, double temperature, double nominal_temperature,
                                                  std::optional<itf::WireResistanceModel> selection = std::nullopt);
Result<double> evaluateWireResistance(const itf::Conductor& conductor, const WireGeometryQuery& query, double length, double temperature,
                                      double nominal_temperature);
Result<double> evaluateViaResistance(const itf::Via& via, double width, double length, double temperature, double nominal_temperature);
}  // namespace ircx::process

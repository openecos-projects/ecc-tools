// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "lef/detail/LefTechImportState.h"
#include "lef/detail/LefTechPropertyParsing.h"
#include "lef/detail/parser/LayerPropertyParser.h"
#include "lefiLayer.hpp"
#include "tech/antenna/AntennaRuleTypes.h"

namespace eccdb::lef_detail::tech_import {

using namespace LefDefParser;

namespace {

namespace layer_property = grammar::layer;

using Staging = TechImport::State;
using property_parsing::upper;

TechLef58LayerType lef58LayerType(std::string value)
{
  value = upper(std::move(value));
  if (value == "POLYROUTING")
    return TechLef58LayerType::kPolyRouting;
  if (value == "MIMCAP")
    return TechLef58LayerType::kMimCap;
  if (value == "TSV")
    return TechLef58LayerType::kTsv;
  if (value == "PASSIVATION")
    return TechLef58LayerType::kPassivation;
  if (value == "TRIMPOLY")
    return TechLef58LayerType::kTrimPoly;
  if (value == "NWELL")
    return TechLef58LayerType::kNWell;
  if (value == "PWELL")
    return TechLef58LayerType::kPWell;
  if (value == "BELOWDIEEDGE")
    return TechLef58LayerType::kBelowDieEdge;
  if (value == "ABOVEDIEEDGE")
    return TechLef58LayerType::kAboveDieEdge;
  if (value == "DIFFUSION")
    return TechLef58LayerType::kDiffusion;
  if (value == "TRIMMETAL")
    return TechLef58LayerType::kTrimMetal;
  if (value == "MEOL")
    return TechLef58LayerType::kMeol;
  if (value == "PADMETAL")
    return TechLef58LayerType::kPadMetal;
  if (value == "TSVMETAL")
    return TechLef58LayerType::kTsvMetal;
  if (value == "STACKEDMIMCAP")
    return TechLef58LayerType::kStackedMimCap;
  if (value == "SPECIALCUT")
    return TechLef58LayerType::kSpecialCut;
  if (value == "WELLDISTANCE")
    return TechLef58LayerType::kWellDistance;
  if (value == "CPODE")
    return TechLef58LayerType::kCpode;
  if (value == "HIGHR")
    return TechLef58LayerType::kHighR;
  if (value == "REGION")
    return TechLef58LayerType::kRegion;
  if (value == "RCBLOCKAGE")
    return TechLef58LayerType::kRcBlockage;
  if (value == "ABUTFILLER")
    return TechLef58LayerType::kAbutFiller;
  if (value == "ABUTLOGIC")
    return TechLef58LayerType::kAbutLogic;
  return TechLef58LayerType::kNone;
}

TechMastersliceType mastersliceType(TechLef58LayerType type)
{
  switch (type) {
    case TechLef58LayerType::kNWell:
      return TechMastersliceType::kNWell;
    case TechLef58LayerType::kPWell:
      return TechMastersliceType::kPWell;
    case TechLef58LayerType::kAboveDieEdge:
      return TechMastersliceType::kAboveDieEdge;
    case TechLef58LayerType::kBelowDieEdge:
      return TechMastersliceType::kBelowDieEdge;
    case TechLef58LayerType::kDiffusion:
      return TechMastersliceType::kDiffusion;
    case TechLef58LayerType::kTrimPoly:
      return TechMastersliceType::kTrimPoly;
    case TechLef58LayerType::kTrimMetal:
      return TechMastersliceType::kTrimMetal;
    case TechLef58LayerType::kRegion:
      return TechMastersliceType::kRegion;
    default:
      return TechMastersliceType::kNone;
  }
}

std::string numberText(double value)
{
  std::ostringstream stream;
  stream << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
  return stream.str();
}

void appendLayer(Staging& staging, StagedLayer layer)
{
  if (layer.info.name.empty()) {
    throw std::runtime_error("LEF LAYER name is empty");
  }
  if (!staging.layer_names.emplace(layer.info.name).second) {
    throw std::runtime_error("duplicate LEF LAYER name: " + layer.info.name);
  }
  staging.layers.push_back(std::move(layer));
}

TechRoutingDirection routingDirection(const char* value)
{
  const auto direction = upper(value == nullptr ? std::string{} : std::string(value));
  if (direction == "HORIZONTAL") {
    return TechRoutingDirection::kHorizontal;
  }
  if (direction == "VERTICAL") {
    return TechRoutingDirection::kVertical;
  }
  if (direction == "DIAG45") {
    return TechRoutingDirection::kDiag45;
  }
  if (direction == "DIAG135") {
    return TechRoutingDirection::kDiag135;
  }
  return TechRoutingDirection::kUnknown;
}

std::vector<TechProperty> layerProperties(const lefiLayer& source)
{
  std::vector<TechProperty> properties;
  properties.reserve(static_cast<size_t>(source.numProps()));
  for (int index = 0; index < source.numProps(); ++index) {
    const auto* name = source.propName(index);
    if (name == nullptr || *name == '\0') {
      throw std::runtime_error("LEF LAYER property name is empty");
    }
    const auto* text = source.propValue(index);
    properties.push_back(TechProperty{.name = name, .value = text == nullptr ? numberText(source.propNumber(index)) : std::string(text)});
  }
  return properties;
}

void appendAntennaPwl(AntennaModel& target, AntennaMetric metric, lefiAntennaPWL* source)
{
  if (source == nullptr) {
    return;
  }
  AntennaPwl pwl{.metric = metric};
  pwl.points.reserve(static_cast<size_t>(source->numPWL()));
  for (int index = 0; index < source->numPWL(); ++index) {
    pwl.points.push_back(AntennaPwlPoint{.x = source->PWLdiffusion(index), .y = source->PWLratio(index)});
  }
  target.pwls.push_back(std::move(pwl));
  target.flags |= AntennaModelFlag::kHasPwls;
}

void appendAntennaValue(AntennaModel& target, AntennaMetric metric, double value, uint32_t flags = 0)
{
  target.values.push_back(AntennaValue{.metric = metric, .flags = flags, .value = value});
  target.flags |= AntennaModelFlag::kHasValues;
}

AntennaModel stageAntennaModel(lefiAntennaModel& source, bool cut_layer)
{
  AntennaModel target;
  if (source.antennaOxide() != nullptr) {
    target.oxide = source.antennaOxide();
  }

  if (source.hasAntennaAreaRatio())
    appendAntennaValue(target, AntennaMetric::kAreaRatio, source.antennaAreaRatio());
  if (source.hasAntennaDiffAreaRatio())
    appendAntennaValue(target, AntennaMetric::kDiffAreaRatio, source.antennaDiffAreaRatio());
  if (source.hasAntennaCumAreaRatio())
    appendAntennaValue(target, AntennaMetric::kCumAreaRatio, source.antennaCumAreaRatio());
  if (source.hasAntennaCumDiffAreaRatio())
    appendAntennaValue(target, AntennaMetric::kCumDiffAreaRatio, source.antennaCumDiffAreaRatio());
  if (source.hasAntennaAreaFactor()) {
    appendAntennaValue(target, cut_layer ? AntennaMetric::kCutAreaFactor : AntennaMetric::kAreaFactor, source.antennaAreaFactor(),
                       source.hasAntennaAreaFactorDUO() ? AntennaValueFlag::kDiffuseOnly : 0u);
  }
  if (source.hasAntennaSideAreaRatio())
    appendAntennaValue(target, AntennaMetric::kSideAreaRatio, source.antennaSideAreaRatio());
  if (source.hasAntennaDiffSideAreaRatio()) {
    appendAntennaValue(target, AntennaMetric::kDiffSideAreaRatio, source.antennaDiffSideAreaRatio());
  }
  if (source.hasAntennaCumSideAreaRatio()) {
    appendAntennaValue(target, AntennaMetric::kCumSideAreaRatio, source.antennaCumSideAreaRatio());
  }
  if (source.hasAntennaCumDiffSideAreaRatio()) {
    appendAntennaValue(target, AntennaMetric::kCumDiffSideAreaRatio, source.antennaCumDiffSideAreaRatio());
  }
  if (source.hasAntennaSideAreaFactor()) {
    appendAntennaValue(target, AntennaMetric::kSideAreaFactor, source.antennaSideAreaFactor(),
                       source.hasAntennaSideAreaFactorDUO() ? AntennaValueFlag::kDiffuseOnly : 0u);
  }
  if (source.hasAntennaCumRoutingPlusCut()) {
    appendAntennaValue(target, AntennaMetric::kCumRoutingPlusCut, 1.0, AntennaValueFlag::kBoolean);
    target.flags |= AntennaModelFlag::kHasBooleanValues;
  }
  if (source.hasAntennaGatePlusDiff())
    appendAntennaValue(target, AntennaMetric::kGatePlusDiff, source.antennaGatePlusDiff());
  if (source.hasAntennaAreaMinusDiff())
    appendAntennaValue(target, AntennaMetric::kAreaMinusDiff, source.antennaAreaMinusDiff());

  appendAntennaPwl(target, AntennaMetric::kDiffAreaRatioPwl,
                   source.hasAntennaDiffAreaRatioPWL() ? source.antennaDiffAreaRatioPWL() : nullptr);
  appendAntennaPwl(target, AntennaMetric::kCumDiffAreaRatioPwl,
                   source.hasAntennaCumDiffAreaRatioPWL() ? source.antennaCumDiffAreaRatioPWL() : nullptr);
  appendAntennaPwl(target, AntennaMetric::kDiffSideAreaRatioPwl,
                   source.hasAntennaDiffSideAreaRatioPWL() ? source.antennaDiffSideAreaRatioPWL() : nullptr);
  appendAntennaPwl(target, AntennaMetric::kCumDiffSideAreaRatioPwl,
                   source.hasAntennaCumDiffSideAreaRatioPWL() ? source.antennaCumDiffSideAreaRatioPWL() : nullptr);
  appendAntennaPwl(target, AntennaMetric::kAreaDiffReducePwl,
                   source.hasAntennaAreaDiffReducePWL() ? source.antennaAreaDiffReducePWL() : nullptr);
  return target;
}

std::optional<TechLayerAntenna> stageLayerAntenna(lefiLayer& source, bool cut_layer)
{
  TechLayerAntenna target;
  target.models.reserve(static_cast<size_t>(source.numAntennaModel()) + 1u);
  for (int index = 0; index < source.numAntennaModel(); ++index) {
    auto* model = source.antennaModel(index);
    if (model != nullptr) {
      auto staged = stageAntennaModel(*model, cut_layer);
      // lefiLayer allocates all lower oxide slots when a file starts at (for
      // example) OXIDE3.  Those slots carry an oxide name but no rule and are
      // parser bookkeeping, not source declarations.
      if (!staged.values.empty() || !staged.layer_values.empty() || !staged.pwls.empty()) {
        target.models.push_back(std::move(staged));
      }
    }
  }

  // LEF 5.3 stores these two technology-layer values outside ANTENNAMODEL.
  // Keep them in the same default model so a read/write cycle does not drop
  // legacy technology files.
  if (source.hasAntennaLength() || source.hasAntennaArea()) {
    // These legacy values belong to the default/OXIDE1 slot.  The first
    // parser model may be OXIDE2 or another explicit model, so using front()
    // would attach the values to the wrong oxide.
    const auto default_model = std::find_if(target.models.begin(), target.models.end(),
                                            [](const AntennaModel& model) { return model.oxide.empty() || model.oxide == "OXIDE1"; });
    auto& model = default_model == target.models.end() ? target.models.emplace_back() : *default_model;
    if (source.hasAntennaLength())
      appendAntennaValue(model, AntennaMetric::kLengthFactor, source.antennaLength());
    if (source.hasAntennaArea())
      appendAntennaValue(model, AntennaMetric::kAreaFactor, source.antennaArea());
  }

  if (target.models.empty()) {
    return std::nullopt;
  }
  target.flags |= TechLayerAntennaFlag::kHasModels;
  return target;
}

StagedRoutingLayer stageRoutingLayer(lefiLayer& source)
{
  StagedRoutingLayer result;
  if (source.hasDirection()) {
    result.direction = routingDirection(source.direction());
  }
  if (source.hasPitch()) {
    result.pitch_form = TechRoutingAxisValueForm::kBothXY;
    result.pitch = std::pair{source.pitch(), source.pitch()};
  } else if (source.hasXYPitch()) {
    result.pitch_form = TechRoutingAxisValueForm::kSeparateXY;
    result.pitch = std::pair{source.pitchX(), source.pitchY()};
  }
  if (source.hasOffset()) {
    result.offset_form = TechRoutingAxisValueForm::kBothXY;
    result.offset = std::pair{source.offset(), source.offset()};
  } else if (source.hasXYOffset()) {
    result.offset_form = TechRoutingAxisValueForm::kSeparateXY;
    result.offset = std::pair{source.offsetX(), source.offsetY()};
  }
  if (source.hasWidth()) {
    result.width = source.width();
  }
  if (source.hasMinwidth()) {
    result.min_width = source.minwidth();
  }
  if (source.hasMaxwidth()) {
    result.max_width = source.maxwidth();
  }
  if (source.hasDiagWidth()) {
    result.diag_width = source.diagWidth();
  }
  if (source.hasDiagSpacing()) {
    result.diag_spacing = source.diagSpacing();
  }
  if (source.hasWireExtension()) {
    result.wire_extension = source.wireExtension();
  }
  if (source.hasThickness()) {
    result.thickness = source.thickness();
  }
  if (source.hasHeight()) {
    result.height = source.height();
  }
  if (source.hasShrinkage()) {
    result.shrinkage = source.shrinkage();
  }
  if (source.hasCapMultiplier()) {
    result.cap_multiplier = source.capMultiplier();
  }
  if (source.hasFillActiveSpacing()) {
    result.fill_active_spacing = source.fillActiveSpacing();
  }
  if (source.hasArea()) {
    result.area = source.area();
  }
  if (source.hasResistance()) {
    result.resistance = source.resistance();
  }
  if (source.hasCapacitance()) {
    result.capacitance = source.capacitance();
  }
  if (source.hasEdgeCap()) {
    result.edge_capacitance = source.edgeCap();
  }
  if (source.hasMinimumDensity()) {
    result.min_density = source.minimumDensity();
  }
  if (source.hasMaximumDensity()) {
    result.max_density = source.maximumDensity();
  }
  if (source.hasDensityCheckWindow()) {
    result.density_check_window = std::pair{source.densityCheckWindowLength(), source.densityCheckWindowWidth()};
  }
  if (source.hasDensityCheckStep()) {
    result.density_check_step = source.densityCheckStep();
  }
  if (source.hasProtrusion()) {
    result.protrusion = std::array{source.protrusionWidth1(), source.protrusionLength(), source.protrusionWidth2()};
  }
  result.poly_routing = source.hasLayerType() && upper(source.layerType()) == "POLYROUTING";
  result.rules = lef_detail::stageRoutingRules(source);
  return result;
}

StagedCutLayer stageCutLayer(lefiLayer& source)
{
  StagedCutLayer result;
  if (source.hasWidth()) {
    result.width = source.width();
  }
  if (source.hasResistancePerCut()) {
    result.resistance_per_cut = source.resistancePerCut();
  }
  result.rules = lef_detail::stageCutRules(source);
  return result;
}

StagedImplantLayer stageImplantLayer(const lefiLayer& source)
{
  StagedImplantLayer result;
  if (source.hasWidth()) {
    result.min_width = source.width();
  }
  result.spacing_rules.reserve(static_cast<size_t>(source.numSpacing()));
  for (int index = 0; index < source.numSpacing(); ++index) {
    StagedImplantSpacing rule{.min_spacing = source.spacing(index)};
    if (source.hasSpacingName(index)) {
      const auto* name = source.spacingName(index);
      if (name == nullptr || *name == '\0') {
        throw std::runtime_error("LEF IMPLANT SPACING peer layer name is empty");
      }
      rule.other_layer = name;
    }
    result.spacing_rules.push_back(std::move(rule));
  }
  return result;
}

StagedLayer stageLayer(lefiLayer& source)
{
  if (source.need58PropsProcessing()) {
    source.parseLEF58Layer();
  }
  if (!source.hasType() || source.type() == nullptr) {
    throw std::runtime_error("LEF LAYER has no TYPE: " + std::string(source.name() == nullptr ? "" : source.name()));
  }

  TechLayerInfo info{.name = source.name() == nullptr ? std::string{} : std::string(source.name())};
  if (source.hasMask()) {
    if (source.mask() <= 0) {
      throw std::runtime_error("LEF LAYER MASK must be positive: " + info.name);
    }
    info.mask_count = static_cast<uint32_t>(source.mask());
  }
  if (source.hasLayerType() && source.layerType() != nullptr) {
    info.lef58_type = lef58LayerType(source.layerType());
  }
  auto properties = layerProperties(source);
  for (const auto& property : properties) {
    const auto property_name = upper(property.name);
    if (property_name == "LEF58_TYPE") {
      std::string parsed_type;
      if (!layer_property::parse_lef58_type(property.value.begin(), property.value.end(), parsed_type)) {
        throw std::runtime_error("failed to parse LEF58_TYPE property");
      }
      const auto type = lef58LayerType(parsed_type);
      if (type == TechLef58LayerType::kNone)
        throw std::runtime_error("unsupported LEF58_TYPE " + parsed_type);
      if (info.lef58_type != TechLef58LayerType::kNone && info.lef58_type != type)
        throw std::runtime_error("conflicting LEF58_TYPE values on layer " + info.name);
      info.lef58_type = type;
    } else if (property_name == "LEF58_BACKSIDE") {
      if (!layer_property::parse_lef58_backside(property.value.begin(), property.value.end())) {
        throw std::runtime_error("failed to parse LEF58_BACKSIDE property");
      }
      info.flags |= TechLayerInfoFlag::kLef58Backside;
    }
  }

  const auto type = upper(source.type());
  StagedLayerPayload payload;
  if (type == "ROUTING") {
    payload = stageRoutingLayer(source);
    if (info.lef58_type == TechLef58LayerType::kPolyRouting)
      std::get<StagedRoutingLayer>(payload).poly_routing = true;
  } else if (type == "CUT") {
    payload = stageCutLayer(source);
  } else if (type == "IMPLANT") {
    payload = stageImplantLayer(source);
  } else if (type == "MASTERSLICE") {
    payload = StagedMastersliceLayer{.subtype = mastersliceType(info.lef58_type)};
  } else if (type == "OVERLAP") {
    payload = StagedOverlapLayer{};
  } else {
    throw std::runtime_error("unsupported LEF LAYER TYPE " + type + ": " + info.name);
  }
  return StagedLayer{.info = std::move(info),
                     .payload = std::move(payload),
                     .properties = std::move(properties),
                     .antenna = stageLayerAntenna(source, type == "CUT")};
}

}  // namespace

int layerCallback(lefrCallbackType_e type, lefiLayer* source, lefiUserData user_data) noexcept
{
  return lef_detail::guardedCallback(user_data, [&](lef_detail::ParserState& parser) {
    auto& staging = *parser.tech;
    if (type != lefrLayerCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 LAYER callback");
    }
    appendLayer(staging, stageLayer(*source));
  });
}

}  // namespace eccdb::lef_detail::tech_import

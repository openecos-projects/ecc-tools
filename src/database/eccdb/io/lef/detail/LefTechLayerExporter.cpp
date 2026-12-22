// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <ostream>
#include <sstream>
#include <stdexcept>

#include "antenna/AntennaService.h"
#include "lef/detail/TechLefWriter.h"
#include "tech/antenna/TechLayerAntennaComponents.h"

namespace eccdb::lef_export_detail {

namespace {

[[nodiscard]] const char* mastersliceTypeName(TechMastersliceType type)
{
  switch (type) {
    case TechMastersliceType::kNWell:
      return "NWELL";
    case TechMastersliceType::kPWell:
      return "PWELL";
    case TechMastersliceType::kAboveDieEdge:
      return "ABOVEDIEEDGE";
    case TechMastersliceType::kBelowDieEdge:
      return "BELOWDIEEDGE";
    case TechMastersliceType::kDiffusion:
      return "DIFFUSION";
    case TechMastersliceType::kTrimPoly:
      return "TRIMPOLY";
    case TechMastersliceType::kTrimMetal:
      return "TRIMMETAL";
    case TechMastersliceType::kRegion:
      return "REGION";
    case TechMastersliceType::kNone:
      break;
  }
  throw std::invalid_argument("MASTERSLICE has no LEF58 subtype");
}

[[nodiscard]] const char* lef58LayerTypeName(TechLef58LayerType type)
{
  switch (type) {
    case TechLef58LayerType::kPolyRouting:
      return "POLYROUTING";
    case TechLef58LayerType::kMimCap:
      return "MIMCAP";
    case TechLef58LayerType::kTsv:
      return "TSV";
    case TechLef58LayerType::kPassivation:
      return "PASSIVATION";
    case TechLef58LayerType::kTrimPoly:
      return "TRIMPOLY";
    case TechLef58LayerType::kNWell:
      return "NWELL";
    case TechLef58LayerType::kPWell:
      return "PWELL";
    case TechLef58LayerType::kBelowDieEdge:
      return "BELOWDIEEDGE";
    case TechLef58LayerType::kAboveDieEdge:
      return "ABOVEDIEEDGE";
    case TechLef58LayerType::kDiffusion:
      return "DIFFUSION";
    case TechLef58LayerType::kTrimMetal:
      return "TRIMMETAL";
    case TechLef58LayerType::kMeol:
      return "MEOL";
    case TechLef58LayerType::kPadMetal:
      return "PADMETAL";
    case TechLef58LayerType::kTsvMetal:
      return "TSVMETAL";
    case TechLef58LayerType::kStackedMimCap:
      return "STACKEDMIMCAP";
    case TechLef58LayerType::kSpecialCut:
      return "SPECIALCUT";
    case TechLef58LayerType::kWellDistance:
      return "WELLDISTANCE";
    case TechLef58LayerType::kCpode:
      return "CPODE";
    case TechLef58LayerType::kHighR:
      return "HIGHR";
    case TechLef58LayerType::kRegion:
      return "REGION";
    case TechLef58LayerType::kRcBlockage:
      return "RCBLOCKAGE";
    case TechLef58LayerType::kAbutFiller:
      return "ABUTFILLER";
    case TechLef58LayerType::kAbutLogic:
      return "ABUTLOGIC";
    case TechLef58LayerType::kNone:
      break;
  }
  throw std::invalid_argument("layer has no LEF58_TYPE");
}

}  // namespace

void TechLefWriter::writeLayers()
{
  for (const auto layer : _database.layerSequence()) {
    writeLayer(layer);
  }

  const auto& registry = _database.techRegistry().registry();
  std::vector<TechOverlapLayerId> overlaps;
  const auto overlap_view = registry.view<const TechLayerInfo, const TechOverlapLayer>();
  overlaps.reserve(overlap_view.size_hint());
  for (const auto entity : overlap_view) {
    overlaps.emplace_back(entity);
  }
  std::sort(overlaps.begin(), overlaps.end(), [&](TechOverlapLayerId lhs, TechOverlapLayerId rhs) {
    return layerName(TechLayerId{lhs.entity()}) < layerName(TechLayerId{rhs.entity()});
  });
  for (const auto overlap : overlaps) {
    writeLayer(TechLayerId{overlap.entity()});
  }

  const auto layer_view = registry.view<const TechLayerInfo>();
  for (const auto entity : layer_view) {
    const auto id = TechLayerId{entity};
    const bool in_sequence = std::any_of(_database.layerSequence().begin(), _database.layerSequence().end(),
                                         [&](TechLayerId sequence_id) { return sequence_id == id; });
    if (!in_sequence && !registry.all_of<TechOverlapLayer>(entity)) {
      throw std::logic_error("a non-OVERLAP technology layer is absent from TechLayerSequence");
    }
  }
}

void TechLefWriter::writeLayer(TechLayerId id)
{
  const auto& registry = _database.techRegistry().registry();
  const auto& info = _database.layerInfo(id);
  _output << "LAYER " << info.name << "\n";

  if (registry.all_of<TechRoutingLayer>(id.entity())) {
    writeRoutingLayer(TechRoutingLayerId{id.entity()}, info);
  } else if (registry.all_of<TechCutLayer>(id.entity())) {
    writeCutLayer(TechCutLayerId{id.entity()}, info);
  } else if (registry.all_of<TechImplantLayer>(id.entity())) {
    writeImplantLayer(TechImplantLayerId{id.entity()}, info);
  } else if (registry.all_of<TechMastersliceLayer>(id.entity())) {
    writeMastersliceLayer(TechMastersliceLayerId{id.entity()}, info);
  } else if (registry.all_of<TechOverlapLayer>(id.entity())) {
    writeOverlapLayer(info);
  } else {
    throw std::logic_error("technology layer has no recognized layer component");
  }

  _output << "END " << info.name << "\n\n";
}

void TechLefWriter::writeLayerPrefix(const TechLayerInfo& info, std::string_view type)
{
  _output << "  TYPE " << type << " ;\n";
  if (info.mask_count != 1u) {
    _output << "  MASK " << info.mask_count << " ;\n";
  }
}

const char* TechLefWriter::antennaValueName(AntennaMetric metric)
{
  switch (metric) {
    case AntennaMetric::kLengthFactor:
      return "ANTENNALENGTHFACTOR";
    case AntennaMetric::kAreaRatio:
      return "ANTENNAAREARATIO";
    case AntennaMetric::kDiffAreaRatio:
      return "ANTENNADIFFAREARATIO";
    case AntennaMetric::kCumAreaRatio:
      return "ANTENNACUMAREARATIO";
    case AntennaMetric::kCumDiffAreaRatio:
      return "ANTENNACUMDIFFAREARATIO";
    case AntennaMetric::kAreaFactor:
      return "ANTENNAAREAFACTOR";
    case AntennaMetric::kCutAreaFactor:
      return "ANTENNAAREAFACTOR";
    case AntennaMetric::kSideAreaRatio:
      return "ANTENNASIDEAREARATIO";
    case AntennaMetric::kDiffSideAreaRatio:
      return "ANTENNADIFFSIDEAREARATIO";
    case AntennaMetric::kCumSideAreaRatio:
      return "ANTENNACUMSIDEAREARATIO";
    case AntennaMetric::kCumDiffSideAreaRatio:
      return "ANTENNACUMDIFFSIDEAREARATIO";
    case AntennaMetric::kSideAreaFactor:
      return "ANTENNASIDEAREAFACTOR";
    case AntennaMetric::kGatePlusDiff:
      return "ANTENNAGATEPLUSDIFF";
    case AntennaMetric::kAreaMinusDiff:
      return "ANTENNAAREAMINUSDIFF";
    default:
      return nullptr;
  }
}

const char* TechLefWriter::antennaPwlName(AntennaMetric metric)
{
  switch (metric) {
    case AntennaMetric::kDiffAreaRatioPwl:
      return "ANTENNADIFFAREARATIO";
    case AntennaMetric::kCumDiffAreaRatioPwl:
      return "ANTENNACUMDIFFAREARATIO";
    case AntennaMetric::kDiffSideAreaRatioPwl:
      return "ANTENNADIFFSIDEAREARATIO";
    case AntennaMetric::kCumDiffSideAreaRatioPwl:
      return "ANTENNACUMDIFFSIDEAREARATIO";
    case AntennaMetric::kAreaDiffReducePwl:
      return "ANTENNAAREADIFFREDUCEPWL";
    default:
      return nullptr;
  }
}

void TechLefWriter::writeLayerAntenna(TechLayerId id)
{
  const AntennaService antenna_service(_database);
  const auto* antenna = antenna_service.layerAntenna(id);
  if (antenna == nullptr) {
    return;
  }
  for (const auto& model : antenna->models) {
    if (!model.oxide.empty()) {
      _output << "  ANTENNAMODEL " << model.oxide << " ;\n";
    }
    for (const auto& value : model.values) {
      if (value.metric == AntennaMetric::kCumRoutingPlusCut || (value.flags & AntennaValueFlag::kBoolean) != 0u) {
        if (value.metric != AntennaMetric::kCumRoutingPlusCut) {
          throw std::logic_error("unknown boolean antenna metric");
        }
        _output << "  ANTENNACUMROUTINGPLUSCUT ;\n";
        continue;
      }
      const auto* name = antennaValueName(value.metric);
      if (name == nullptr) {
        throw std::logic_error("antenna metric is not representable in a technology LEF layer");
      }
      _output << "  " << name << ' ' << lef_export_detail::number(value.value);
      if ((value.flags & AntennaValueFlag::kDiffuseOnly) != 0u) {
        if (value.metric != AntennaMetric::kAreaFactor && value.metric != AntennaMetric::kCutAreaFactor
            && value.metric != AntennaMetric::kSideAreaFactor) {
          throw std::logic_error("DIFFUSEONLY is attached to an invalid antenna metric");
        }
        _output << " DIFFUSEONLY";
      }
      _output << " ;\n";
    }
    for (const auto& pwl : model.pwls) {
      const auto* name = antennaPwlName(pwl.metric);
      if (name == nullptr) {
        throw std::logic_error("antenna PWL metric is not representable in a technology LEF layer");
      }
      _output << "  " << name;
      if (pwl.metric != AntennaMetric::kAreaDiffReducePwl) {
        _output << " PWL";
      }
      _output << " ( ";
      for (const auto& point : pwl.points) {
        _output << "( " << lef_export_detail::number(point.x) << ' ' << lef_export_detail::number(point.y) << " ) ";
      }
      _output << ") ;\n";
    }
  }
}

void TechLefWriter::writeImplantLayer(TechImplantLayerId id, const TechLayerInfo& info)
{
  const auto& storage = _database.implantLayerStorage();
  const auto& layer = storage.implantLayer(id);
  writeLayerPrefix(info, "IMPLANT");
  if (hasFlag(layer.flags, TechImplantLayerFlag::kHasMinWidth)) {
    _output << "  WIDTH " << distance(layer.min_width) << " ;\n";
  }
  for (const auto& rule : storage.spacingRules(id)) {
    _output << "  SPACING " << distance(rule.min_spacing);
    if (hasFlag(rule.flags, TechImplantSpacingRuleFlag::kHasOtherLayer)) {
      _output << " LAYER " << layerName(TechLayerId{rule.other_layer.entity()});
    }
    _output << " ;\n";
  }
  writeLayerProperties(info, _database.layerProperties(TechLayerId{id.entity()}));
}

void TechLefWriter::writeMastersliceLayer(TechMastersliceLayerId id, const TechLayerInfo& info)
{
  const auto& storage = _database.mastersliceLayerStorage();
  const auto& layer = storage.mastersliceLayer(id);
  const auto& properties = _database.layerProperties(TechLayerId{id.entity()});
  writeLayerPrefix(info, "MASTERSLICE");
  if (info.lef58_type == TechLef58LayerType::kNone && layer.subtype != TechMastersliceType::kNone
      && !hasProperty(properties, "LEF58_TYPE")) {
    writeProperty("LEF58_TYPE", std::string("TYPE ") + mastersliceTypeName(layer.subtype) + " ;");
  }
  if (storage.hasTrimmedMetalRule(id) && !hasProperty(properties, "LEF58_TRIMMEDMETAL")) {
    const auto& rule = storage.trimmedMetalRule(id);
    std::string value = "TRIMMEDMETAL " + layerName(TechLayerId{rule.metal_layer.entity()});
    if (hasFlag(rule.flags, TechTrimmedMetalRuleFlag::kHasMask)) {
      value += " MASK " + std::to_string(rule.mask);
    }
    writeProperty("LEF58_TRIMMEDMETAL", value + " ;");
  }
  writeLayerProperties(info, properties);
}

void TechLefWriter::writeOverlapLayer(const TechLayerInfo& info)
{
  writeLayerPrefix(info, "OVERLAP");
  const auto id = _database.findLayer(info.name);
  writeLayerProperties(info, _database.layerProperties(id));
}

void TechLefWriter::writeLayerProperties(const TechLayerInfo& info, const std::vector<TechProperty>& properties)
{
  if (info.lef58_type != TechLef58LayerType::kNone && !hasProperty(properties, "LEF58_TYPE")) {
    writeProperty("LEF58_TYPE", std::string("TYPE ") + lef58LayerTypeName(info.lef58_type) + " ;");
  }
  if (hasFlag(info.flags, TechLayerInfoFlag::kLef58Backside) && !hasProperty(properties, "LEF58_BACKSIDE")) {
    writeProperty("LEF58_BACKSIDE", "BACKSIDE ;");
  }
  writeStoredProperties(properties);
}

void TechLefWriter::writeStoredProperties(const std::vector<TechProperty>& properties)
{
  for (const auto& property : properties) {
    writeProperty(property.name, property.value);
  }
}

}  // namespace eccdb::lef_export_detail

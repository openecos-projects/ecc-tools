// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "def/detail/DefImportContext.h"
#include "defiComponent.hpp"
#include "defiPinCap.hpp"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "tech/common/AntennaRuleTypes.h"

namespace eccdb::def_detail {

using namespace LefDefParser;

namespace {

DesignPlacementStatus componentPlacement(const defiComponent& source)
{
  if (source.isPlaced()) {
    return DesignPlacementStatus::kPlaced;
  }
  if (source.isFixed()) {
    return DesignPlacementStatus::kFixed;
  }
  if (source.isCover()) {
    return DesignPlacementStatus::kCover;
  }
  return DesignPlacementStatus::kUnplaced;
}

DesignPlacementStatus pinPlacement(const defiPin& source)
{
  if (source.isPlaced()) {
    return DesignPlacementStatus::kPlaced;
  }
  if (source.isFixed()) {
    return DesignPlacementStatus::kFixed;
  }
  if (source.isCover()) {
    return DesignPlacementStatus::kCover;
  }
  return DesignPlacementStatus::kUnplaced;
}

DesignPlacementStatus portPlacement(const defiPinPort& source)
{
  if (source.isPlaced()) {
    return DesignPlacementStatus::kPlaced;
  }
  if (source.isFixed()) {
    return DesignPlacementStatus::kFixed;
  }
  if (source.isCover()) {
    return DesignPlacementStatus::kCover;
  }
  return DesignPlacementStatus::kUnplaced;
}

DesignInstanceSource instanceSource(const char* value)
{
  const auto name = upper(requiredText(value, "COMPONENT SOURCE"));
  if (name == "NETLIST") {
    return DesignInstanceSource::kNetlist;
  }
  if (name == "DIST") {
    return DesignInstanceSource::kDist;
  }
  if (name == "USER") {
    return DesignInstanceSource::kUser;
  }
  if (name == "TIMING") {
    return DesignInstanceSource::kTiming;
  }
  throw std::runtime_error("unsupported COMPONENT SOURCE: " + name);
}

DesignIoPinDirection pinDirection(const char* value)
{
  const auto name = upper(requiredText(value, "PIN DIRECTION"));
  if (name == "INPUT") {
    return DesignIoPinDirection::kInput;
  }
  if (name == "OUTPUT") {
    return DesignIoPinDirection::kOutput;
  }
  if (name == "INOUT") {
    return DesignIoPinDirection::kInOut;
  }
  if (name == "FEEDTHRU") {
    return DesignIoPinDirection::kFeedThru;
  }
  throw std::runtime_error("unsupported PIN DIRECTION: " + name);
}

void directSetPinPlacement(DesignBlockPinInput& pin, DesignPlacementStatus status, Point origin, DesignOrientation orient)
{
  pin.flags |= DesignIoPinPortFlag::kHasPlacement;
  pin.placement_status = status;
  pin.origin = origin;
  pin.orientation = orient;
}

void appendDefPinAntennaLayerValue(DesignBlockTermAntenna& target, AntennaMetric metric, int value, bool has_layer, const char* layer)
{
  target.layer_values.push_back(AntennaLayerValue{
      .metric = metric, .flags = 0u, .layer = has_layer && layer != nullptr ? layer : std::string{}, .value = static_cast<double>(value)});
  target.flags |= DesignBlockTermAntennaFlag::kHasLayerValues;
}

template <typename Count, typename Value, typename HasLayer, typename Layer>
void appendDefPinAntennaValues(DesignBlockTermAntenna& target, AntennaMetric metric, Count count, Value value, HasLayer has_layer,
                               Layer layer)
{
  for (int index = 0; index < count(); ++index) {
    appendDefPinAntennaLayerValue(target, metric, value(index), has_layer(index), layer(index));
  }
}

template <typename Count, typename Value, typename HasLayer, typename Layer>
void appendDefPinAntennaModelValues(AntennaModel& target, AntennaMetric metric, Count count, Value value, HasLayer has_layer, Layer layer)
{
  for (int index = 0; index < count(); ++index) {
    target.layer_values.push_back(AntennaLayerValue{.metric = metric,
                                                    .flags = 0u,
                                                    .layer = has_layer(index) && layer(index) != nullptr ? layer(index) : std::string{},
                                                    .value = static_cast<double>(value(index))});
    target.flags |= AntennaModelFlag::kHasLayerValues;
  }
}

void directParsePinAntenna(const defiPin& source, DesignBlockTermAntenna& target)
{
  appendDefPinAntennaValues(
      target, AntennaMetric::kPartialMetalArea, [&source]() { return source.numAPinPartialMetalArea(); },
      [&source](int index) { return source.APinPartialMetalArea(index); },
      [&source](int index) { return source.hasAPinPartialMetalAreaLayer(index) != 0; },
      [&source](int index) { return source.APinPartialMetalAreaLayer(index); });
  appendDefPinAntennaValues(
      target, AntennaMetric::kPartialMetalSideArea, [&source]() { return source.numAPinPartialMetalSideArea(); },
      [&source](int index) { return source.APinPartialMetalSideArea(index); },
      [&source](int index) { return source.hasAPinPartialMetalSideAreaLayer(index) != 0; },
      [&source](int index) { return source.APinPartialMetalSideAreaLayer(index); });
  appendDefPinAntennaValues(
      target, AntennaMetric::kDiffArea, [&source]() { return source.numAPinDiffArea(); },
      [&source](int index) { return source.APinDiffArea(index); }, [&source](int index) { return source.hasAPinDiffAreaLayer(index) != 0; },
      [&source](int index) { return source.APinDiffAreaLayer(index); });
  appendDefPinAntennaValues(
      target, AntennaMetric::kPartialCutArea, [&source]() { return source.numAPinPartialCutArea(); },
      [&source](int index) { return source.APinPartialCutArea(index); },
      [&source](int index) { return source.hasAPinPartialCutAreaLayer(index) != 0; },
      [&source](int index) { return source.APinPartialCutAreaLayer(index); });

  for (int model_index = 0; model_index < source.numAntennaModel(); ++model_index) {
    auto* parsed = source.antennaModel(model_index);
    if (parsed == nullptr) {
      continue;
    }
    AntennaModel model;
    if (const char* oxide = parsed->antennaOxide(); oxide != nullptr) {
      model.oxide = oxide;
    }
    appendDefPinAntennaModelValues(
        model, AntennaMetric::kGateArea, [&parsed]() { return parsed->numAPinGateArea(); },
        [&parsed](int index) { return parsed->APinGateArea(index); },
        [&parsed](int index) { return parsed->hasAPinGateAreaLayer(index) != 0; },
        [&parsed](int index) { return parsed->APinGateAreaLayer(index); });
    appendDefPinAntennaModelValues(
        model, AntennaMetric::kMaxAreaCar, [&parsed]() { return parsed->numAPinMaxAreaCar(); },
        [&parsed](int index) { return parsed->APinMaxAreaCar(index); },
        [&parsed](int index) { return parsed->hasAPinMaxAreaCarLayer(index) != 0; },
        [&parsed](int index) { return parsed->APinMaxAreaCarLayer(index); });
    appendDefPinAntennaModelValues(
        model, AntennaMetric::kMaxSideAreaCar, [&parsed]() { return parsed->numAPinMaxSideAreaCar(); },
        [&parsed](int index) { return parsed->APinMaxSideAreaCar(index); },
        [&parsed](int index) { return parsed->hasAPinMaxSideAreaCarLayer(index) != 0; },
        [&parsed](int index) { return parsed->APinMaxSideAreaCarLayer(index); });
    appendDefPinAntennaModelValues(
        model, AntennaMetric::kMaxCutCar, [&parsed]() { return parsed->numAPinMaxCutCar(); },
        [&parsed](int index) { return parsed->APinMaxCutCar(index); },
        [&parsed](int index) { return parsed->hasAPinMaxCutCarLayer(index) != 0; },
        [&parsed](int index) { return parsed->APinMaxCutCarLayer(index); });
    if (!model.layer_values.empty()) {
      model.flags |= AntennaModelFlag::kHasLayerValues;
    }
    target.models.push_back(std::move(model));
  }
  if (!target.layer_values.empty()) {
    target.flags |= DesignBlockTermAntennaFlag::kHasLayerValues;
  }
  if (!target.models.empty()) {
    target.flags |= DesignBlockTermAntennaFlag::kHasModels;
  }
}

template <typename Source>
void directParsePinGeometry(const Source& source, DesignBlockPinInput& pin, DirectContext& context, std::string_view field)
{
  for (int index = 0; index < source.numLayer(); ++index) {
    int ll_x = 0;
    int ll_y = 0;
    int ur_x = 0;
    int ur_y = 0;
    source.bounds(index, &ll_x, &ll_y, &ur_x, &ur_y);
    const auto layer_name = requiredText(source.layer(index), std::string(field) + " LAYER");
    DesignPinRectangle rectangle{.layer = requiredMapped(context.layers, layer_name),
                                 .rectangle = Rect{ll_x, ll_y, ur_x, ur_y}.normalized()};
    if (source.layerMask(index) != 0) {
      rectangle.flags |= DesignPinShapeFlag::kHasMask;
      rectangle.mask = static_cast<uint32_t>(source.layerMask(index));
    }
    if (source.hasLayerSpacing(index)) {
      rectangle.flags |= DesignPinShapeFlag::kHasSpacing;
      rectangle.spacing = source.layerSpacing(index);
    }
    if (source.hasLayerDesignRuleWidth(index)) {
      rectangle.flags |= DesignPinShapeFlag::kHasDesignRuleWidth;
      rectangle.design_rule_width = source.layerDesignRuleWidth(index);
    }
    pin.rectangles.push_back(std::move(rectangle));
  }
  for (int index = 0; index < source.numPolygons(); ++index) {
    DesignPinPolygon polygon{
        .layer = requiredMapped(context.layers, requiredText(source.polygonName(index), std::string(field) + " POLYGON layer")),
        .points = points(source.getPolygon(index), std::string(field) + " POLYGON")};
    if (source.polygonMask(index) != 0) {
      polygon.flags |= DesignPinShapeFlag::kHasMask;
      polygon.mask = static_cast<uint32_t>(source.polygonMask(index));
    }
    if (source.hasPolygonSpacing(index)) {
      polygon.flags |= DesignPinShapeFlag::kHasSpacing;
      polygon.spacing = source.polygonSpacing(index);
    }
    if (source.hasPolygonDesignRuleWidth(index)) {
      polygon.flags |= DesignPinShapeFlag::kHasDesignRuleWidth;
      polygon.design_rule_width = source.polygonDesignRuleWidth(index);
    }
    pin.polygons.push_back(std::move(polygon));
  }
  for (int index = 0; index < source.numVias(); ++index) {
    const auto via_name = requiredText(source.viaName(index), std::string(field) + " VIA");
    const auto technology = context.tech_vias.find(via_name);
    const auto local = context.design.routingStorage().findVia(via_name);
    if ((technology != context.tech_vias.end()) == static_cast<bool>(local))
      throw std::runtime_error("PIN VIA name must resolve to exactly one Design or Tech VIA: " + via_name);
    DesignPinVia via{.origin = {source.viaPtX(index), source.viaPtY(index)}};
    via.top_mask = static_cast<uint32_t>(source.viaTopMask(index));
    via.cut_mask = static_cast<uint32_t>(source.viaCutMask(index));
    via.bottom_mask = static_cast<uint32_t>(source.viaBottomMask(index));
    if (via.top_mask != 0u || via.cut_mask != 0u || via.bottom_mask != 0u)
      via.flags |= DesignPinViaFlag::kHasMask;
    if (technology != context.tech_vias.end())
      via.tech_via = technology->second;
    else
      via.design_via = local;
    pin.vias.push_back(std::move(via));
  }
}

}  // namespace

int directComponentCallback(defrCallbackType_e type, defiComponent* source, defiUserData user_data) noexcept
{
  const auto status = directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrComponentCbkType || source == nullptr)
      throw std::runtime_error("invalid SI2 COMPONENT callback");
    const auto name = requiredText(source->id(), "COMPONENT name");
    if (context.design.netlistStorage().findInstance(name))
      throw std::runtime_error("duplicate DEF COMPONENT: " + name);
    const auto master_name = requiredText(source->name(), "COMPONENT master");
    DesignInstance instance{
        .name = name, .master = requiredMapped(context.masters, master_name), .placement_status = componentPlacement(*source)};
    std::vector<Rect> region_bounds;
    if (source->hasSource())
      instance.source = instanceSource(source->source());
    if (instance.placement_status != DesignPlacementStatus::kUnplaced) {
      instance.origin = {source->placementX(), source->placementY()};
      instance.orientation = orientation(source->placementOrientStr());
    }
    if (source->hasWeight()) {
      instance.flags |= DesignInstanceFlag::kHasWeight;
      instance.weight = source->weight();
    }
    std::string region_name;
    if (source->hasRegionName() && source->hasRegionBounds())
      throw std::runtime_error("COMPONENT cannot use named and inline regions together: " + name);
    if (source->hasRegionName()) {
      instance.flags |= DesignInstanceFlag::kHasRegion;
      region_name = requiredText(source->regionName(), "COMPONENT REGION");
      if (const auto found = context.design.constraintStorage().findRegion(region_name); found)
        instance.region = found;
      else
        instance.flags &= ~DesignInstanceFlag::kHasRegion;
    }
    if (source->hasRegionBounds()) {
      int count = 0;
      int* ll_x = nullptr;
      int* ll_y = nullptr;
      int* ur_x = nullptr;
      int* ur_y = nullptr;
      source->regionBounds(&count, &ll_x, &ll_y, &ur_x, &ur_y);
      if (count <= 0 || ll_x == nullptr || ll_y == nullptr || ur_x == nullptr || ur_y == nullptr)
        throw std::runtime_error("COMPONENT has invalid inline REGION bounds: " + name);
      instance.flags |= DesignInstanceFlag::kHasRegionBounds;
      region_bounds.reserve(static_cast<std::size_t>(count));
      for (int index = 0; index < count; ++index) {
        region_bounds.push_back(Rect{ll_x[index], ll_y[index], ur_x[index], ur_y[index]}.normalized());
      }
    }
    if (source->hasHalo()) {
      instance.flags |= DesignInstanceFlag::kHasHalo;
      if (source->hasHaloSoft())
        instance.flags |= DesignInstanceFlag::kHaloSoft;
      source->haloEdges(&instance.halo.left, &instance.halo.bottom, &instance.halo.right, &instance.halo.top);
    }
    // Si2's hasRouteHalo() returns the distance, so an explicit zero-distance
    // halo is detected by its layer clause instead of losing that constraint.
    if (const char* min_layer = source->minLayer(); min_layer != nullptr && *min_layer != '\0') {
      instance.flags |= DesignInstanceFlag::kHasRouteHalo;
      instance.route_halo.distance = source->haloDist();
      instance.route_halo.min_layer
          = directRoutingLayer(context, requiredText(source->minLayer(), "COMPONENT ROUTEHALO minimum layer"), "COMPONENT ROUTEHALO");
      instance.route_halo.max_layer
          = directRoutingLayer(context, requiredText(source->maxLayer(), "COMPONENT ROUTEHALO maximum layer"), "COMPONENT ROUTEHALO");
    }
    directDiagnostic(context, "COMPONENT EEQ/GENERATE/FOREIGN",
                     static_cast<std::size_t>(source->hasEEQ() + source->hasGenerate() + source->hasForeignName()));
    directDiagnostic(context, "COMPONENT MASKSHIFT", static_cast<std::size_t>(source->maskShiftSize()));
    const auto id = context.design.netlistStorage().createInstance(std::move(instance), region_bounds);
    storeProperties(context, id.entity(), *source);
    if (!region_name.empty() && !context.design.constraintStorage().findRegion(region_name))
      context.pending_regions.push_back({.instance = id, .name = region_name});
  });
  // Si2 normally frees a component's property strings when the next
  // component begins. Its destructor omits those strings for the last one.
  if (source != nullptr && source->numProps() != 0)
    source->clear();
  return status;
}

int directPinCallback(defrCallbackType_e type, defiPin* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrPinCbkType || source == nullptr)
      throw std::runtime_error("invalid SI2 PIN callback");
    const auto name = requiredText(source->pinName(), "PIN name");
    if (context.design.netlistStorage().findIoPin(name))
      throw std::runtime_error("duplicate DEF PIN: " + name);
    const auto net = requiredText(source->netName(), "PIN NET");
    DesignBlockTerm term{.name = name};
    if (source->hasDirection())
      term.direction = pinDirection(source->direction());
    if (source->hasUse())
      term.use = signalUse(source->use());
    if (source->hasSpecial())
      term.flags |= DesignIoPinFlag::kSpecial;
    std::vector<DesignBlockPinInput> pins;
    DesignBlockPinInput implicit_pin;
    if (source->hasPlacement())
      directSetPinPlacement(implicit_pin, pinPlacement(*source), Point{source->placementX(), source->placementY()},
                            orientation(source->orientStr()));
    directParsePinGeometry(*source, implicit_pin, context, "PIN");
    if ((implicit_pin.flags & DesignIoPinPortFlag::kHasPlacement) != 0u || !implicit_pin.rectangles.empty()
        || !implicit_pin.polygons.empty() || !implicit_pin.vias.empty())
      pins.push_back(std::move(implicit_pin));
    for (int port_index = 0; port_index < source->numPorts(); ++port_index) {
      const auto* port_source = source->pinPort(port_index);
      if (port_source == nullptr)
        throw std::runtime_error("SI2 returned a null PIN PORT");
      DesignBlockPinInput block_pin{.flags = DesignIoPinPortFlag::kExplicit};
      if (port_source->hasPlacement())
        directSetPinPlacement(block_pin, portPlacement(*port_source), Point{port_source->placementX(), port_source->placementY()},
                              orientation(port_source->orientStr()));
      directParsePinGeometry(*port_source, block_pin, context, "PIN PORT");
      pins.push_back(std::move(block_pin));
    }
    directDiagnostic(context, "PIN NETEXPR/SENSITIVITY",
                     static_cast<std::size_t>(source->hasNetExpr() + source->hasSupplySensitivity() + source->hasGroundSensitivity()));
    const auto id = context.design.netlistStorage().createIoPin(std::move(term), std::move(pins));
    DesignBlockTermAntenna antenna;
    directParsePinAntenna(*source, antenna);
    if (antenna.flags != 0u) {
      context.antenna.setBlockTermAntenna(id, std::move(antenna));
    }
    context.pending_pin_nets.push_back({.pin = id, .net = net});
  });
}

}  // namespace eccdb::def_detail

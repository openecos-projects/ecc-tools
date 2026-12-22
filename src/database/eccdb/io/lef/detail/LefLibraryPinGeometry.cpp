// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <string_view>
#include <tuple>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "antenna/AntennaService.h"
#include "lef/detail/LefLibraryImportState.h"

namespace eccdb::lef_detail::library_import {

using namespace LefDefParser;

namespace {

LibraryMasterTermDirection termDirection(const char* value)
{
  const auto direction = upper(requiredText(value, "PIN DIRECTION"));
  if (direction == "INPUT") {
    return LibraryMasterTermDirection::kInput;
  }
  if (direction == "OUTPUT") {
    return LibraryMasterTermDirection::kOutput;
  }
  if (direction == "OUTPUT TRISTATE") {
    return LibraryMasterTermDirection::kOutputTriState;
  }
  if (direction == "INOUT") {
    return LibraryMasterTermDirection::kInOut;
  }
  if (direction == "FEEDTHRU") {
    return LibraryMasterTermDirection::kFeedThru;
  }
  throw std::runtime_error("unsupported LEF PIN DIRECTION: " + direction);
}

LibraryMasterTermUse termUse(const char* value)
{
  const auto use = upper(requiredText(value, "PIN USE"));
  if (use == "SIGNAL" || use == "DATA") {
    return LibraryMasterTermUse::kSignal;
  }
  if (use == "ANALOG") {
    return LibraryMasterTermUse::kAnalog;
  }
  if (use == "POWER") {
    return LibraryMasterTermUse::kPower;
  }
  if (use == "GROUND") {
    return LibraryMasterTermUse::kGround;
  }
  if (use == "CLOCK") {
    return LibraryMasterTermUse::kClock;
  }
  if (use == "TIEOFF") {
    return LibraryMasterTermUse::kTieOff;
  }
  if (use == "SCAN") {
    return LibraryMasterTermUse::kScan;
  }
  if (use == "RESET") {
    return LibraryMasterTermUse::kReset;
  }
  throw std::runtime_error("unsupported LEF PIN USE: " + use);
}

LibraryMasterTermShape termShape(const char* value)
{
  const auto shape = upper(requiredText(value, "PIN SHAPE"));
  if (shape == "ABUTMENT") {
    return LibraryMasterTermShape::kAbutment;
  }
  if (shape == "RING") {
    return LibraryMasterTermShape::kRing;
  }
  if (shape == "FEEDTHRU") {
    return LibraryMasterTermShape::kFeedThru;
  }
  throw std::runtime_error("unsupported LEF PIN SHAPE: " + shape);
}

void appendAntennaValue(LibraryMasterTermAntenna& target, AntennaMetric metric, double value, const char* layer)
{
  if (layer != nullptr && *layer != '\0') {
    target.layer_values.push_back(AntennaLayerValue{.metric = metric, .layer = layer, .value = value});
    target.flags |= LibraryMasterTermAntennaFlag::kHasLayerValues;
  } else {
    target.values.push_back(AntennaValue{.metric = metric, .value = value});
    target.flags |= LibraryMasterTermAntennaFlag::kHasValues;
  }
}

void appendAntennaModelValue(AntennaModel& target, AntennaMetric metric, double value, const char* layer)
{
  if (layer != nullptr && *layer != '\0') {
    target.layer_values.push_back(AntennaLayerValue{.metric = metric, .layer = layer, .value = value});
    target.flags |= AntennaModelFlag::kHasLayerValues;
  } else {
    target.values.push_back(AntennaValue{.metric = metric, .value = value});
    target.flags |= AntennaModelFlag::kHasValues;
  }
}

template <typename Value, typename Layer>
void appendPinAntennaArray(LibraryMasterTermAntenna& target, int count, Value&& value, Layer&& layer, AntennaMetric metric)
{
  for (int index = 0; index < count; ++index) {
    appendAntennaValue(target, metric, value(index), layer(index));
  }
}

template <typename Value, typename Layer>
void appendPinAntennaModelArray(AntennaModel& target, int count, Value&& value, Layer&& layer, AntennaMetric metric)
{
  for (int index = 0; index < count; ++index) {
    appendAntennaModelValue(target, metric, value(index), layer(index));
  }
}

LibraryMasterTermAntenna stagePinAntenna(const lefiPin& source)
{
  LibraryMasterTermAntenna result;
  appendPinAntennaArray(
      result, source.numAntennaSize(), [&](int index) { return source.antennaSize(index); },
      [&](int index) { return source.antennaSizeLayer(index); }, AntennaMetric::kSize);
  appendPinAntennaArray(
      result, source.numAntennaMetalArea(), [&](int index) { return source.antennaMetalArea(index); },
      [&](int index) { return source.antennaMetalAreaLayer(index); }, AntennaMetric::kMetalArea);
  appendPinAntennaArray(
      result, source.numAntennaMetalLength(), [&](int index) { return source.antennaMetalLength(index); },
      [&](int index) { return source.antennaMetalLengthLayer(index); }, AntennaMetric::kMetalLength);
  appendPinAntennaArray(
      result, source.numAntennaPartialMetalArea(), [&](int index) { return source.antennaPartialMetalArea(index); },
      [&](int index) { return source.antennaPartialMetalAreaLayer(index); }, AntennaMetric::kPartialMetalArea);
  appendPinAntennaArray(
      result, source.numAntennaPartialMetalSideArea(), [&](int index) { return source.antennaPartialMetalSideArea(index); },
      [&](int index) { return source.antennaPartialMetalSideAreaLayer(index); }, AntennaMetric::kPartialMetalSideArea);
  appendPinAntennaArray(
      result, source.numAntennaPartialCutArea(), [&](int index) { return source.antennaPartialCutArea(index); },
      [&](int index) { return source.antennaPartialCutAreaLayer(index); }, AntennaMetric::kPartialCutArea);
  appendPinAntennaArray(
      result, source.numAntennaDiffArea(), [&](int index) { return source.antennaDiffArea(index); },
      [&](int index) { return source.antennaDiffAreaLayer(index); }, AntennaMetric::kDiffArea);

  result.models.reserve(static_cast<size_t>(source.numAntennaModel()));
  for (int index = 0; index < source.numAntennaModel(); ++index) {
    const auto* source_model = source.antennaModel(index);
    if (source_model == nullptr) {
      throw std::runtime_error("LEF PIN returned a null ANTENNAMODEL");
    }
    AntennaModel model;
    if (const auto* oxide = source_model->antennaOxide(); oxide != nullptr) {
      model.oxide = oxide;
    }
    appendPinAntennaModelArray(
        model, source_model->numAntennaGateArea(), [&](int item) { return source_model->antennaGateArea(item); },
        [&](int item) { return source_model->antennaGateAreaLayer(item); }, AntennaMetric::kGateArea);
    appendPinAntennaModelArray(
        model, source_model->numAntennaMaxAreaCar(), [&](int item) { return source_model->antennaMaxAreaCar(item); },
        [&](int item) { return source_model->antennaMaxAreaCarLayer(item); }, AntennaMetric::kMaxAreaCar);
    appendPinAntennaModelArray(
        model, source_model->numAntennaMaxSideAreaCar(), [&](int item) { return source_model->antennaMaxSideAreaCar(item); },
        [&](int item) { return source_model->antennaMaxSideAreaCarLayer(item); }, AntennaMetric::kMaxSideAreaCar);
    appendPinAntennaModelArray(
        model, source_model->numAntennaMaxCutCar(), [&](int item) { return source_model->antennaMaxCutCar(item); },
        [&](int item) { return source_model->antennaMaxCutCarLayer(item); }, AntennaMetric::kMaxCutCar);
    if (!model.values.empty() || !model.layer_values.empty() || !model.oxide.empty() || source_model->hasReturn()) {
      model.flags |= (!model.values.empty() ? AntennaModelFlag::kHasValues : 0u)
                     | (!model.layer_values.empty() ? AntennaModelFlag::kHasLayerValues : 0u);
      result.models.push_back(std::move(model));
    }
  }
  if (!result.models.empty()) {
    result.flags |= LibraryMasterTermAntennaFlag::kHasModels;
  }
  return result;
}

void mergeAntenna(LibraryMasterTermAntenna& target, LibraryMasterTermAntenna source)
{
  target.flags |= source.flags;
  target.values.insert(target.values.end(), std::make_move_iterator(source.values.begin()), std::make_move_iterator(source.values.end()));
  target.layer_values.insert(target.layer_values.end(), std::make_move_iterator(source.layer_values.begin()),
                             std::make_move_iterator(source.layer_values.end()));
  target.models.insert(target.models.end(), std::make_move_iterator(source.models.begin()), std::make_move_iterator(source.models.end()));
}

// AntennaService retains the last entry for each canonical key. LEF
// terminal areas are additive within the same oxide, metric and layer,
// including when one logical PIN was split into multiple declarations.
void accumulateTerminalAreas(LibraryMasterTermAntenna& pin)
{
  using Key = std::tuple<std::string_view, AntennaMetric, std::string_view>;
  std::map<Key, double> totals;
  const auto add = [&](auto& entry, std::string_view oxide, std::string_view layer) {
    if (entry.metric == AntennaMetric::kGateArea || entry.metric == AntennaMetric::kDiffArea
        || entry.metric == AntennaMetric::kPartialMetalArea || entry.metric == AntennaMetric::kPartialMetalSideArea
        || entry.metric == AntennaMetric::kPartialCutArea) {
      entry.value = (totals[{oxide, entry.metric, layer}] += entry.value);
    }
  };
  for (auto& entry : pin.values) add(entry, {}, {});
  for (auto& entry : pin.layer_values) add(entry, {}, entry.layer);
  for (auto& model : pin.models) {
    const auto oxide = model.oxide.empty() ? std::string_view{"OXIDE1"} : std::string_view{model.oxide};
    for (auto& entry : model.values) add(entry, oxide, {});
    for (auto& entry : model.layer_values) add(entry, oxide, entry.layer);
  }
}

LibraryMasterPortClass portClass(const char* value)
{
  const auto type = upper(requiredText(value, "PORT CLASS"));
  if (type == "NONE") {
    return LibraryMasterPortClass::kNone;
  }
  if (type == "CORE") {
    return LibraryMasterPortClass::kCore;
  }
  if (type == "BUMP") {
    return LibraryMasterPortClass::kBump;
  }
  throw std::runtime_error("unsupported LEF PORT CLASS: " + type);
}

template <typename Shape, typename Function>
void forEachOffset(const Shape& shape, Function function)
{
  // OpenDB treats LEF iterate counts as rounded loop bounds.
  const auto count_x = std::lround(shape.xStart);
  const auto count_y = std::lround(shape.yStart);
  for (long x = 0; x < count_x; ++x) {
    for (long y = 0; y < count_y; ++y) {
      function(static_cast<double>(x) * shape.xStep, static_cast<double>(y) * shape.yStep);
    }
  }
}

template <typename Shape>
std::vector<MicronPoint> stagePoints(const Shape& shape, double dx = 0.0, double dy = 0.0)
{
  std::vector<MicronPoint> points;
  points.reserve(static_cast<size_t>(shape.numPoints));
  for (int index = 0; index < shape.numPoints; ++index) {
    points.emplace_back(shape.x[index] + dx, shape.y[index] + dy);
  }
  return points;
}

enum class GeometryKind
{
  kPort,
  kObstruction,
};

StagedGeometry stageGeometry(const lefiGeometries& source, LefNamePool& names, GeometryKind kind)
{
  const bool obstruction = kind == GeometryKind::kObstruction;
  StagedGeometry result;
  StagedLayerClause* layer = nullptr;
  const auto requireLayer = [&]() -> StagedLayerClause& {
    if (layer == nullptr) {
      throw std::runtime_error("LEF geometry appears before LAYER");
    }
    return *layer;
  };
  for (int index = 0; index < source.numItems(); ++index) {
    switch (source.itemType(index)) {
      case lefiGeomClassE:
        if (!obstruction) {
          result.port_class = portClass(source.getClass(index));
        }
        break;
      case lefiGeomLayerE:
        result.layers.push_back({.layer = names.intern(requiredName(source.getLayer(index), "geometry LAYER"))});
        layer = &result.layers.back();
        break;
      case lefiGeomWidthE:
        requireLayer().path_width = source.getWidth(index);
        if (obstruction) {
          layer->flags |= LibraryObsLayerFlag::kHasPathWidth;
        }
        break;
      case lefiGeomLayerExceptPgNetE:
        if (obstruction) {
          requireLayer().flags |= LibraryObsLayerFlag::kExceptPgNet;
        }
        break;
      case lefiGeomLayerMinSpacingE:
        if (obstruction) {
          requireLayer().flags |= LibraryObsLayerFlag::kHasSpacing;
          layer->spacing = source.getLayerMinSpacing(index);
        }
        break;
      case lefiGeomLayerRuleWidthE:
        if (obstruction) {
          requireLayer().flags |= LibraryObsLayerFlag::kHasDesignRuleWidth;
          layer->design_rule_width = source.getLayerRuleWidth(index);
        }
        break;
      case lefiGeomRectE: {
        const auto& rect = *source.getRect(index);
        requireLayer().rectangles.emplace_back(StagedRect{rect.xl, rect.yl, rect.xh, rect.yh});
        break;
      }
      case lefiGeomRectIterE: {
        const auto& rect = *source.getRectIter(index);
        auto& rectangles = requireLayer().rectangles;
        forEachOffset(rect, [&](double dx, double dy) {
          rectangles.emplace_back(StagedRect{rect.xl + dx, rect.yl + dy, rect.xh + dx, rect.yh + dy});
        });
        break;
      }
      case lefiGeomPolygonE:
        requireLayer().polygons.push_back(stagePoints(*source.getPolygon(index)));
        break;
      case lefiGeomPolygonIterE: {
        const auto& polygon = *source.getPolygonIter(index);
        auto& polygons = requireLayer().polygons;
        forEachOffset(polygon, [&](double dx, double dy) { polygons.push_back(stagePoints(polygon, dx, dy)); });
        break;
      }
      case lefiGeomPathE: {
        auto& clause = requireLayer();
        clause.rectangles.emplace_back(StagedPath{clause.path_width, stagePoints(*source.getPath(index))});
        break;
      }
      case lefiGeomPathIterE: {
        const auto& path = *source.getPathIter(index);
        auto& clause = requireLayer();
        forEachOffset(path, [&](double dx, double dy) {
          clause.rectangles.emplace_back(StagedPath{clause.path_width, stagePoints(path, dx, dy)});
        });
        break;
      }
      case lefiGeomViaE: {
        const auto& via = *source.getVia(index);
        result.vias.push_back({names.intern(requiredName(via.name, "geometry VIA")), {via.x, via.y}});
        break;
      }
      case lefiGeomViaIterE: {
        const auto& via = *source.getViaIter(index);
        const auto name = names.intern(requiredName(via.name, "geometry VIA"));
        forEachOffset(via, [&](double dx, double dy) { result.vias.push_back({name, {via.x + dx, via.y + dy}}); });
        break;
      }
      default:
        break;
    }
  }
  return result;
}

Point toPoint(const MicronPoint& point, int32_t units)
{
  return {toDbu(point.first, units, "geometry X"), toDbu(point.second, units, "geometry Y")};
}

void appendPath(std::vector<Rect>& rectangles, const StagedPath& path, const Staging& staging, TechLayerId layer)
{
  const auto units = *staging.units;
  const auto& registry = staging.technology.techRegistry().registry();
  int32_t width = 0;
  if (path.width != 0.0) {
    width = toDbu(path.width, units, "geometry PATH width");
  } else if (registry.all_of<TechRoutingLayer>(layer.entity())) {
    width = registry.get<const TechRoutingLayer>(layer.entity()).width;
  }

  // Match OpenDB's symmetric half-width and Manhattan segment handling.
  const int64_t half_width = width >> 1;
  const auto coordinate = [](int64_t value) {
    if (value < std::numeric_limits<int32_t>::min() || value > std::numeric_limits<int32_t>::max()) {
      throw std::runtime_error("geometry PATH is outside int32 DBU range");
    }
    return static_cast<int32_t>(value);
  };
  const auto appendSegment = [&](Point start, Point end) {
    if (start.x == end.x || start.y == end.y) {
      rectangles.push_back(
          {coordinate(std::min(start.x, end.x) - half_width), coordinate(std::min(start.y, end.y) - half_width),
           coordinate(std::max(start.x, end.x) + half_width), coordinate(std::max(start.y, end.y) + half_width)});
    }
  };
  if (path.points.empty()) {
    return;
  }
  auto previous = toPoint(path.points.front(), units);
  if (path.points.size() == 1) {
    appendSegment(previous, previous);
  }
  for (size_t index = 1; index < path.points.size(); ++index) {
    const auto point = toPoint(path.points[index], units);
    appendSegment(previous, point);
    previous = point;
  }
}

template <typename Input>
Input materializeGeometry(const StagedGeometry& source, const Staging& staging)
{
  const auto units = *staging.units;
  Input result;
  if constexpr (std::is_same_v<Input, LibraryMasterPort>) {
    result.port_class = source.port_class;
  }
  result.layer_clauses.reserve(source.layers.size());
  for (const auto& clause : source.layers) {
    const auto name = staging.names.get(clause.layer);
    const auto found = staging.layers.find(name);
    if (found == staging.layers.end()) {
      throw std::runtime_error("Library geometry references an unknown Tech LAYER: " + std::string(name));
    }
    auto& target = result.layer_clauses.emplace_back();
    target.layer = found->second;
    if constexpr (std::is_same_v<Input, LibraryMasterObs>) {
      target.flags = clause.flags;
      target.spacing = toDbu(clause.spacing, units, "OBS SPACING");
      target.design_rule_width = toDbu(clause.design_rule_width, units, "OBS DESIGNRULEWIDTH");
      target.path_width = toDbu(clause.path_width, units, "OBS WIDTH");
    }
    target.geometry.rects.reserve(clause.rectangles.size());
    for (const auto& shape : clause.rectangles) {
      if (const auto* rect = std::get_if<StagedRect>(&shape)) {
        target.geometry.rects.push_back(Rect{toDbu(rect->x1, units, "RECT X1"), toDbu(rect->y1, units, "RECT Y1"),
                                    toDbu(rect->x2, units, "RECT X2"), toDbu(rect->y2, units, "RECT Y2")}.normalized());
      } else {
        appendPath(target.geometry.rects, std::get<StagedPath>(shape), staging, target.layer);
      }
    }
    target.geometry.polygons.reserve(clause.polygons.size());
    for (const auto& polygon : clause.polygons) {
      auto& points = target.geometry.polygons.emplace_back().points;
      points.reserve(polygon.size());
      for (const auto& point : polygon) {
        points.push_back(toPoint(point, units));
      }
    }
  }

  result.vias.reserve(source.vias.size());
  for (const auto& via : source.vias) {
    const auto name = staging.names.get(via.name);
    const auto found = staging.vias.find(name);
    if (found == staging.vias.end()) {
      throw std::runtime_error("Library geometry references an unknown Tech VIA: " + std::string(name));
    }
    result.vias.push_back({.via = found->second, .origin = toPoint(via.position, units)});
  }
  return result;
}

void recordUnsupportedPinFields(Staging& staging, const lefiPin& source)
{
  recordDiagnostic(staging, "PIN FOREIGN", static_cast<size_t>(source.numForeigns()));
  recordDiagnostic(staging, "PIN PROPERTY", static_cast<size_t>(source.numProperties()));
  recordDiagnostic(staging, "PIN LEQ/MUSTJOIN", static_cast<size_t>(source.hasLEQ() + source.hasMustjoin()));
  recordDiagnostic(staging, "PIN NETEXPR", static_cast<size_t>(source.hasNetExpr()));
  recordDiagnostic(staging, "PIN SUPPLY/GROUND SENSITIVITY",
                   static_cast<size_t>(source.hasSupplySensitivity() + source.hasGroundSensitivity()));
  const size_t electrical = static_cast<size_t>(
      source.hasOutMargin() + source.hasOutResistance() + source.hasInMargin() + source.hasPower() + source.hasLeakage()
      + source.hasMaxload() + source.hasMaxdelay() + source.hasCapacitance() + source.hasResistance() + source.hasPulldownres()
      + source.hasTieoffr() + source.hasVHI() + source.hasVLO() + source.hasRiseVoltage() + source.hasFallVoltage() + source.hasRiseThresh()
      + source.hasFallThresh() + source.hasRiseSatcur() + source.hasFallSatcur() + source.hasCurrentSource() + source.hasTables()
      + source.hasRiseSlewLimit() + source.hasFallSlewLimit());
  recordDiagnostic(staging, "PIN legacy electrical attribute", electrical);
  recordDiagnostic(staging, "PIN TAPERRULE", static_cast<size_t>(source.hasTaperRule()));
}

}  // namespace

void writeTerm(Staging& staging, LibraryCellMasterId master, StagedTerm& source)
{
  auto& library = staging.library;
  auto term = library.masterTermStorage().findMasterTerm(master, source.term.name);
  if (!term) {
    term = library.masterTermStorage().createMasterTermTrusted(master, std::move(source.term));
  } else {
    const auto& current = library.masterTermStorage().masterTerm(term);
    if (current.direction != source.term.direction || current.use != source.term.use || current.shape != source.term.shape) {
      throw std::runtime_error("duplicate LEF PIN has conflicting attributes: " + library.cellMasterStorage().cellMaster(master).name + "/"
                               + source.term.name);
    }
    recordDiagnostic(staging, "MACRO duplicate PIN normalized");
  }
  AntennaService antenna_service(library);
  if (source.antenna.flags != 0u) {
    if (const auto* existing = antenna_service.masterTermAntenna(term); existing != nullptr) {
      auto merged = *existing;
      mergeAntenna(merged, std::move(source.antenna));
      source.antenna = std::move(merged);
    }
    accumulateTerminalAreas(source.antenna);
    antenna_service.setMasterTermAntenna(term, std::move(source.antenna));
  }
  for (const auto& port : source.ports) {
    const auto prepare_start = Clock::now();
    auto input = materializeGeometry<LibraryMasterPort>(port, staging);
    staging.timing.geometry_prepare_microseconds += elapsedMicroseconds(prepare_start);
    const auto write_start = Clock::now();
    static_cast<void>(library.masterPortStorage().createMasterPort(term, std::move(input)));
    staging.timing.geometry_write_microseconds += elapsedMicroseconds(write_start);
  }
}

void writeObs(Staging& staging, LibraryCellMasterId master, const StagedGeometry& source)
{
  const auto prepare_start = Clock::now();
  auto input = materializeGeometry<LibraryMasterObs>(source, staging);
  staging.timing.geometry_prepare_microseconds += elapsedMicroseconds(prepare_start);
  const auto write_start = Clock::now();
  staging.library.cellMasterStorage().appendObs(master, std::move(input));
  staging.timing.geometry_write_microseconds += elapsedMicroseconds(write_start);
}

int pinCallback(lefrCallbackType_e type, lefiPin* source, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::pin_callback_microseconds, [&](Staging& staging) {
    if (type != lefrPinCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 PIN callback");
    }
    StagedTerm target{.term = LibraryMasterTerm{.name = requiredText(source->name(), "PIN name")}};
    if (source->hasDirection()) {
      target.term.direction = termDirection(source->direction());
    }
    if (source->hasUse()) {
      target.term.use = termUse(source->use());
    }
    if (source->hasShape()) {
      target.term.shape = termShape(source->shape());
    }
    target.antenna = stagePinAntenna(*source);
    recordUnsupportedPinFields(staging, *source);
    target.ports.reserve(static_cast<size_t>(source->numPorts()));
    for (int index = 0; index < source->numPorts(); ++index) {
      const auto* port = source->port(index);
      if (port == nullptr) {
        throw std::runtime_error("SI2 returned a null PORT geometry");
      }
      const auto start = Clock::now();
      target.ports.push_back(stageGeometry(*port, staging.names, GeometryKind::kPort));
      staging.timing.geometry_prepare_microseconds += elapsedMicroseconds(start);
    }
    currentMaster(staging).children.emplace_back(std::move(target));
  });
}

int obstructionCallback(lefrCallbackType_e type, lefiObstruction* source, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::obstruction_callback_microseconds, [&](Staging& staging) {
    if (type != lefrObstructionCbkType || source == nullptr || source->geometries() == nullptr) {
      throw std::runtime_error("invalid SI2 OBS callback");
    }
    const auto start = Clock::now();
    currentMaster(staging).children.emplace_back(stageGeometry(*source->geometries(), staging.names, GeometryKind::kObstruction));
    staging.timing.geometry_prepare_microseconds += elapsedMicroseconds(start);
  });
}

}  // namespace eccdb::lef_detail::library_import

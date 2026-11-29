// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "lef/LefLibraryImporter.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <entt/container/dense_map.hpp>
#include <entt/container/dense_set.hpp>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "antenna/AntennaService.h"
#include "lef/detail/LefImport.h"
#include "library/master_term/model/MasterTermComponents.h"

namespace eccdb {
namespace {

using namespace LefDefParser;

using LefNameId = uint32_t;

class LefNamePool
{
 public:
  LefNameId intern(std::string_view value)
  {
    const auto found = _ids.find(value);
    if (found != _ids.end()) {
      return found->second;
    }
    const auto id = static_cast<LefNameId>(_values.size());
    _values.emplace_back(value);
    _ids.emplace(_values.back(), id);
    return id;
  }

  [[nodiscard]] std::string_view get(LefNameId id) const
  {
    if (id >= _values.size()) {
      throw std::out_of_range("invalid staged LEF name id");
    }
    return _values[id];
  }

 private:
  std::deque<std::string> _values;
  entt::dense_map<std::string_view, LefNameId> _ids;
};

std::string_view requiredName(const char* value, const char* field)
{
  if (value == nullptr || *value == '\0') {
    throw std::runtime_error(std::string(field) + " is required");
  }
  return value;
}

struct StagedRect
{
  double x1, y1, x2, y2;
};

using MicronPoint = std::pair<double, double>;

struct StagedPath
{
  double width = 0.0;
  std::vector<MicronPoint> points;
};

struct StagedVia
{
  LefNameId name;
  MicronPoint position;
};

struct StagedLayerClause
{
  LefNameId layer;
  uint32_t flags = 0;
  double spacing = 0.0;
  double design_rule_width = 0.0;
  double path_width = 0.0;
  std::vector<std::variant<StagedRect, StagedPath>> rectangles;
  std::vector<std::vector<MicronPoint>> polygons;
};

struct StagedGeometry
{
  LibraryMasterPortClass port_class = LibraryMasterPortClass::kNone;
  std::vector<StagedLayerClause> layers;
  std::vector<StagedVia> vias;
};

struct StagedTerm
{
  LibraryMasterTerm term;
  LibraryMasterTermAntenna antenna;
  std::vector<StagedGeometry> ports;
};

struct StagedSite
{
  LibrarySite site;
  std::optional<MicronPoint> size;
  // ROWPATTERN is an unsupported SITE attribute.
  bool has_row_pattern = false;
};

struct StagedMaster
{
  LibraryCellMaster master;
  std::optional<std::string> site;
  std::optional<MicronPoint> origin;
  std::optional<MicronPoint> size;
  std::vector<std::variant<StagedTerm, StagedGeometry>> children;
};

}  // namespace

struct lef_detail::LibraryImport::State
{
  const TechStore& technology;
  LibraryStore& library;
  LefLibraryImportTiming& timing;
  std::optional<int32_t> units;
  std::optional<int32_t> declared_units;
  LefNamePool names;
  std::vector<StagedSite> sites;
  entt::dense_map<std::string, size_t> site_indices;
  entt::dense_set<std::string> file_site_names;
  entt::dense_set<std::string> master_names;
  std::optional<StagedMaster> current_master;
  std::vector<std::variant<size_t, StagedMaster>> pending;
  entt::dense_map<std::string, size_t> diagnostics;
  entt::dense_map<std::string_view, TechLayerId> layers;
  entt::dense_map<std::string_view, TechViaMasterId> vias;
  bool committed = false;
};

namespace {

using Staging = lef_detail::LibraryImport::State;
using Clock = std::chrono::steady_clock;

std::string upper(std::string value)
{
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
  return value;
}

std::string requiredText(const char* value, const char* field)
{
  return std::string(requiredName(value, field));
}

void recordDiagnostic(Staging& staging, std::string statement, size_t count = 1)
{
  if (count != 0) {
    staging.diagnostics[std::move(statement)] += count;
  }
}

LibrarySiteClass siteClass(const char* value)
{
  const auto type = upper(requiredText(value, "SITE CLASS"));
  if (type == "CORE") {
    return LibrarySiteClass::kCore;
  }
  if (type == "PAD") {
    return LibrarySiteClass::kPad;
  }
  if (type == "VIRTUAL") {
    return LibrarySiteClass::kVirtual;
  }
  if (type == "CORNER") {
    return LibrarySiteClass::kCorner;
  }
  throw std::runtime_error("unsupported LEF SITE CLASS: " + type);
}

LibraryCellMasterType masterType(const char* value)
{
  static const auto types = [] {
    constexpr std::pair<std::string_view, LibraryCellMasterType> entries[]{
        {"COVER", LibraryCellMasterType::kCover},
        {"COVER BUMP", LibraryCellMasterType::kCoverBump},
        {"RING", LibraryCellMasterType::kRing},
        {"BLOCK", LibraryCellMasterType::kBlock},
        {"BLOCK BLACKBOX", LibraryCellMasterType::kBlockBlackbox},
        {"BLOCK SOFT", LibraryCellMasterType::kBlockSoft},
        {"PAD", LibraryCellMasterType::kPad},
        {"PAD INPUT", LibraryCellMasterType::kPadInput},
        {"PAD OUTPUT", LibraryCellMasterType::kPadOutput},
        {"PAD INOUT", LibraryCellMasterType::kPadInOut},
        {"PAD POWER", LibraryCellMasterType::kPadPower},
        {"PAD SPACER", LibraryCellMasterType::kPadSpacer},
        {"PAD AREAIO", LibraryCellMasterType::kPadAreaIo},
        {"CORE", LibraryCellMasterType::kCore},
        {"CORE FEEDTHRU", LibraryCellMasterType::kCoreFeedThru},
        {"CORE TIEHIGH", LibraryCellMasterType::kCoreTieHigh},
        {"CORE TIELOW", LibraryCellMasterType::kCoreTieLow},
        {"CORE SPACER", LibraryCellMasterType::kCoreSpacer},
        {"CORE ANTENNACELL", LibraryCellMasterType::kCoreAntennaCell},
        {"CORE WELLTAP", LibraryCellMasterType::kCoreWelltap},
        {"ENDCAP", LibraryCellMasterType::kEndcap},
        {"ENDCAP PRE", LibraryCellMasterType::kEndcapPre},
        {"ENDCAP POST", LibraryCellMasterType::kEndcapPost},
        {"ENDCAP TOPLEFT", LibraryCellMasterType::kEndcapTopLeft},
        {"ENDCAP TOPRIGHT", LibraryCellMasterType::kEndcapTopRight},
        {"ENDCAP BOTTOMLEFT", LibraryCellMasterType::kEndcapBottomLeft},
        {"ENDCAP BOTTOMRIGHT", LibraryCellMasterType::kEndcapBottomRight},
    };
    entt::dense_map<std::string_view, LibraryCellMasterType> result;
    result.reserve(std::size(entries));
    for (const auto& [name, type] : entries) {
      result.emplace(name, type);
    }
    return result;
  }();
  const auto type = upper(requiredText(value, "MACRO CLASS"));
  const auto found = types.find(type);
  if (found == types.end()) {
    throw std::runtime_error("unsupported LEF MACRO CLASS: " + type);
  }
  return found->second;
}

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

int32_t technologyUnits(const TechStore& technology)
{
  if (!technology.globalStorage().hasUnits()) {
    throw std::runtime_error("Library LEF import requires Tech DATABASE MICRONS units");
  }
  const auto& units = technology.globalStorage().getUnits();
  if ((units.flags & TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron) == 0u || units.database_units_per_micron <= 0) {
    throw std::runtime_error("Library LEF import requires Tech DATABASE MICRONS units");
  }
  return units.database_units_per_micron;
}

int32_t toDbu(double value, int32_t units, const char* field)
{
  const double scaled = value * static_cast<double>(units);
  if (!std::isfinite(value) || !std::isfinite(scaled) || scaled < static_cast<double>(std::numeric_limits<int32_t>::min())
      || scaled > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside int32 DBU range");
  }
  return static_cast<int32_t>(std::llround(scaled));
}

int32_t fastDbu(double value, int32_t units) noexcept
{
  // Match OpenDB's dbdist(double) conversion.
  return static_cast<int32_t>(std::lround(value * static_cast<double>(units)));
}

int64_t toDbu64(double value, int32_t units, const char* field)
{
  const long double scaled = static_cast<long double>(value) * static_cast<long double>(units);
  if (!std::isfinite(value) || !std::isfinite(scaled) || scaled < static_cast<long double>(std::numeric_limits<int64_t>::min())
      || scaled > static_cast<long double>(std::numeric_limits<int64_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside int64 DBU range");
  }
  return static_cast<int64_t>(std::llround(scaled));
}

uint32_t toUnsignedDbu(double value, int32_t units, const char* field)
{
  if (!std::isfinite(value) || value < 0.0) {
    throw std::runtime_error(std::string(field) + " must be non-negative");
  }
  const double scaled = value * static_cast<double>(units);
  if (!std::isfinite(scaled) || scaled > static_cast<double>(std::numeric_limits<uint32_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside uint32 DBU range");
  }
  return static_cast<uint32_t>(std::llround(scaled));
}

void ensureEmptyTarget(const LibraryStore& library)
{
  const auto* entities = library.libraryRegistry().registry().storage<LibraryEntity>();
  if (entities != nullptr && entities->free_list() != 0u) {
    throw std::logic_error("direct LEF library importer requires a new empty LibraryStore");
  }
  if (!library.geometryRegistry().registry().view<const GeometryShape>().empty()) {
    throw std::logic_error("direct LEF library importer requires an empty geometry registry");
  }
}

void rollbackImport(LibraryStore& library) noexcept
{
  auto& registry = library.libraryRegistry().registry();
  std::vector<LibraryEntity> entities;
  for (const auto [entity] : registry.storage<LibraryEntity>().each()) {
    entities.push_back(entity);
  }
  for (const auto entity : entities) {
    registry.destroy(entity);
  }
  auto& geometry_registry = library.geometryRegistry().registry();
  std::vector<GeometryShapeId> shapes;
  for (const auto entity : geometry_registry.view<const GeometryShape>()) {
    shapes.emplace_back(entity);
  }
  for (const auto shape : shapes) {
    static_cast<void>(library.geometryRegistry().destroy(shape));
  }
}

uint64_t elapsedMicroseconds(Clock::time_point start)
{
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
}

void bindTechnology(Staging& staging)
{
  staging.units = technologyUnits(staging.technology);
  const auto& registry = staging.technology.techRegistry().registry();
  const auto layers = registry.view<const TechLayerInfo>();
  staging.layers.reserve(staging.technology.layerSequence().size());
  for (const auto entity : layers) {
    staging.layers.emplace(layers.get<const TechLayerInfo>(entity).name, TechLayerId{entity});
  }
  const auto vias = registry.view<const TechViaMaster, const TechViaGeometry>();
  staging.vias.reserve(staging.technology.viaMasterStorage().viaMasters().size());
  for (const auto entity : vias) {
    if (!registry.all_of<TechNdrViaDefinition>(entity)) {
      staging.vias.emplace(vias.get<const TechViaMaster>(entity).name, TechViaMasterId{entity});
    }
  }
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
        forEachOffset(
            path, [&](double dx, double dy) { clause.rectangles.emplace_back(StagedPath{clause.path_width, stagePoints(path, dx, dy)}); });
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
  return {fastDbu(point.first, units), fastDbu(point.second, units)};
}

void appendPath(std::vector<Rect>& rectangles, const StagedPath& path, const Staging& staging, TechLayerId layer)
{
  const auto units = *staging.units;
  const auto& registry = staging.technology.techRegistry().registry();
  int32_t width = 0;
  if (path.width != 0.0) {
    width = fastDbu(path.width, units);
  } else if (registry.all_of<TechRoutingLayer>(layer.entity())) {
    width = registry.get<const TechRoutingLayer>(layer.entity()).width;
  }

  // Match OpenDB's symmetric half-width and Manhattan segment handling.
  const int64_t half_width = width >> 1;
  const auto appendSegment = [&](Point start, Point end) {
    if (start.x == end.x || start.y == end.y) {
      rectangles.push_back(
          {static_cast<int32_t>(std::min(start.x, end.x) - half_width), static_cast<int32_t>(std::min(start.y, end.y) - half_width),
           static_cast<int32_t>(std::max(start.x, end.x) + half_width), static_cast<int32_t>(std::max(start.y, end.y) + half_width)});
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
  if constexpr (std::is_same_v<Input, LibraryMasterPortInput>) {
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
    if constexpr (std::is_same_v<Input, LibraryMasterObsInput>) {
      target.flags = clause.flags;
      target.spacing = fastDbu(clause.spacing, units);
      target.design_rule_width = fastDbu(clause.design_rule_width, units);
      target.path_width = fastDbu(clause.path_width, units);
    }
    target.geometry.rects.reserve(clause.rectangles.size());
    for (const auto& shape : clause.rectangles) {
      if (const auto* rect = std::get_if<StagedRect>(&shape)) {
        target.geometry.rects.push_back(
            Rect{fastDbu(rect->x1, units), fastDbu(rect->y1, units), fastDbu(rect->x2, units), fastDbu(rect->y2, units)}.normalized());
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

void writeSite(Staging& staging, const StagedSite& source)
{
  auto site = source.site;
  if (source.size) {
    site.width = toDbu(source.size->first, *staging.units, "SITE width");
    site.height = toDbu(source.size->second, *staging.units, "SITE height");
  }
  static_cast<void>(staging.library.siteStorage().createSiteTrusted(std::move(site)));
}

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
    antenna_service.setMasterTermAntenna(term, std::move(source.antenna));
  }
  for (const auto& port : source.ports) {
    const auto prepare_start = Clock::now();
    auto input = materializeGeometry<LibraryMasterPortInput>(port, staging);
    staging.timing.geometry_prepare_microseconds += elapsedMicroseconds(prepare_start);
    const auto write_start = Clock::now();
    static_cast<void>(library.masterPortStorage().createMasterPortTrusted(term, std::move(input)));
    staging.timing.geometry_write_microseconds += elapsedMicroseconds(write_start);
  }
}

void writeObs(Staging& staging, LibraryCellMasterId master, const StagedGeometry& source)
{
  const auto prepare_start = Clock::now();
  auto input = materializeGeometry<LibraryMasterObsInput>(source, staging);
  staging.timing.geometry_prepare_microseconds += elapsedMicroseconds(prepare_start);
  const auto write_start = Clock::now();
  staging.library.cellMasterStorage().appendObsTrusted(master, std::move(input));
  staging.timing.geometry_write_microseconds += elapsedMicroseconds(write_start);
}

void writeMaster(Staging& staging, StagedMaster& source)
{
  // Create the master and its children in callback order.
  auto& storage = staging.library.cellMasterStorage();
  const auto id = storage.createCellMasterTrusted(LibraryCellMaster{.name = source.master.name});
  for (auto& child : source.children) {
    if (auto* term = std::get_if<StagedTerm>(&child)) {
      writeTerm(staging, id, *term);
    } else {
      writeObs(staging, id, std::get<StagedGeometry>(child));
    }
  }

  auto& master = source.master;
  const auto units = *staging.units;
  if (source.origin) {
    master.origin_x = toDbu64(source.origin->first, units, "MACRO ORIGIN x");
    master.origin_y = toDbu64(source.origin->second, units, "MACRO ORIGIN y");
  }
  if (source.size) {
    master.width = toUnsignedDbu(source.size->first, units, "MACRO width");
    master.height = toUnsignedDbu(source.size->second, units, "MACRO height");
  }
  if (source.site) {
    master.site = staging.library.siteStorage().findSite(*source.site);
  }
  storage.updateCellMasterTrusted(id, std::move(master));
}

StagedMaster& currentMaster(Staging& staging)
{
  if (!staging.current_master) {
    throw std::runtime_error("SI2 MACRO child callback appears outside MACRO");
  }
  return *staging.current_master;
}

void recordUnsupportedMacroFields(Staging& staging, const lefiMacro& source)
{
  recordDiagnostic(staging, "MACRO FOREIGN", static_cast<size_t>(source.numForeigns()));
  recordDiagnostic(staging, "MACRO PROPERTY", static_cast<size_t>(source.numProperties()));
  recordDiagnostic(staging, "MACRO SITE pattern", static_cast<size_t>(source.numSitePattern()));
  recordDiagnostic(staging, "MACRO GENERATOR/GENERATE", static_cast<size_t>(source.hasGenerator() + source.hasGenerate()));
  recordDiagnostic(staging, "MACRO POWER", static_cast<size_t>(source.hasPower()));
  recordDiagnostic(staging, "MACRO EEQ/LEQ", static_cast<size_t>(source.hasEEQ() + source.hasLEQ()));
  recordDiagnostic(staging, "MACRO SOURCE", static_cast<size_t>(source.hasSource()));
  recordDiagnostic(staging, "MACRO CLOCKTYPE", static_cast<size_t>(source.hasClockType()));
  recordDiagnostic(staging, "MACRO FUNCTION", static_cast<size_t>(source.isBuffer() + source.isInverter()));
  recordDiagnostic(staging, "MACRO FIXEDMASK", static_cast<size_t>(source.isFixedMask()));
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

template <typename Function>
int timedCallback(lefiUserData user_data, uint64_t LefLibraryImportTiming::* field, Function&& function) noexcept
{
  return lef_detail::guardedCallback(user_data, [&](lef_detail::ParserState& parser) {
    auto& staging = *parser.library;
    const auto start = Clock::now();
    function(staging);
    staging.timing.*field += elapsedMicroseconds(start);
  });
}

bool sameSite(const StagedSite& lhs, const StagedSite& rhs)
{
  return lhs.site.site_class == rhs.site.site_class && lhs.site.symmetry_x == rhs.site.symmetry_x
         && lhs.site.symmetry_y == rhs.site.symmetry_y && lhs.site.symmetry_r90 == rhs.site.symmetry_r90 && lhs.size == rhs.size
         && !lhs.has_row_pattern && !rhs.has_row_pattern;
}

int siteCallback(lefrCallbackType_e type, lefiSite* source, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::site_callback_microseconds, [&](Staging& staging) {
    if (type != lefrSiteCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 SITE callback");
    }
    StagedSite target{.site = LibrarySite{.name = requiredText(source->name(), "SITE name")}};
    if (!staging.file_site_names.emplace(target.site.name).second) {
      throw std::runtime_error("duplicate LEF SITE name: " + target.site.name);
    }
    if (source->hasClass()) {
      target.site.site_class = siteClass(source->siteClass());
    }
    target.site.symmetry_x = source->hasXSymmetry();
    target.site.symmetry_y = source->hasYSymmetry();
    target.site.symmetry_r90 = source->has90Symmetry();
    if (source->hasSize()) {
      const auto width = source->sizeX();
      const auto height = source->sizeY();
      if (!std::isfinite(width) || !std::isfinite(height) || width < 0.0 || height < 0.0) {
        throw std::runtime_error("SITE SIZE must be non-negative");
      }
      target.size = std::pair{width, height};
    }
    target.has_row_pattern = source->numSites() != 0;
    recordDiagnostic(staging, "SITE ROWPATTERN", static_cast<size_t>(source->numSites()));
    const auto [found, inserted] = staging.site_indices.emplace(target.site.name, staging.sites.size());
    if (!inserted) {
      if (!sameSite(staging.sites[found->second], target)) {
        throw std::runtime_error("conflicting LEF SITE declarations: " + target.site.name);
      }
      return;
    }
    if (staging.units) {
      writeSite(staging, target);
    } else {
      staging.pending.emplace_back(staging.sites.size());
    }
    staging.sites.push_back(std::move(target));
  });
}

int macroBeginCallback(lefrCallbackType_e type, const char* name, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::macro_callback_microseconds, [&](Staging& staging) {
    if (type != lefrMacroBeginCbkType || staging.current_master) {
      throw std::runtime_error("invalid SI2 MACRO begin callback");
    }
    const std::string master_name = requiredText(name, "MACRO name");
    if (!staging.master_names.emplace(master_name).second) {
      throw std::runtime_error("duplicate LEF MACRO name: " + master_name);
    }
    staging.current_master.emplace();
    staging.current_master->master.name = master_name;
  });
}

int macroCallback(lefrCallbackType_e type, lefiMacro* source, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::macro_callback_microseconds, [&](Staging& staging) {
    if (type != lefrMacroCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 MACRO callback");
    }
    auto& target = currentMaster(staging);
    if (target.master.name != requiredName(source->name(), "MACRO name")) {
      throw std::runtime_error("SI2 MACRO callback name mismatch");
    }
    if (source->hasClass()) {
      target.master.type = masterType(source->macroClass());
      target.master.core_filler = target.master.type == LibraryCellMasterType::kCoreSpacer;
      target.master.pad_filler = target.master.type == LibraryCellMasterType::kPadSpacer;
    }
    target.master.symmetry_x = source->hasXSymmetry();
    target.master.symmetry_y = source->hasYSymmetry();
    target.master.symmetry_r90 = source->has90Symmetry();
    if (source->hasOrigin()) {
      target.origin = std::pair{source->originX(), source->originY()};
    }
    if (source->hasSize()) {
      target.size = std::pair{source->sizeX(), source->sizeY()};
    }
    if (source->hasSiteName()) {
      target.site = requiredText(source->siteName(), "MACRO SITE");
      if (!staging.site_indices.contains(*target.site)) {
        throw std::runtime_error("MACRO references an unknown SITE: " + *target.site);
      }
    }
    recordUnsupportedMacroFields(staging, *source);
  });
}

int macroEndCallback(lefrCallbackType_e type, const char* name, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::macro_callback_microseconds, [&](Staging& staging) {
    if (type != lefrMacroEndCbkType) {
      throw std::runtime_error("invalid SI2 MACRO end callback");
    }
    auto& source = currentMaster(staging);
    if (source.master.name != requiredName(name, "MACRO END name")) {
      throw std::runtime_error("SI2 MACRO END name mismatch");
    }
    if (staging.units) {
      writeMaster(staging, source);
    } else {
      staging.pending.emplace_back(std::move(source));
    }
    staging.current_master.reset();
  });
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

int densityCallback(lefrCallbackType_e type, lefiDensity* source, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::macro_callback_microseconds, [&](Staging& staging) {
    if (type != lefrDensityCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 MACRO DENSITY callback");
    }
    static_cast<void>(currentMaster(staging));
    recordDiagnostic(staging, "MACRO DENSITY");
  });
}

int timingCallback(lefrCallbackType_e type, lefiTiming* source, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::macro_callback_microseconds, [&](Staging& staging) {
    if (type != lefrTimingCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 MACRO TIMING callback");
    }
    static_cast<void>(currentMaster(staging));
    recordDiagnostic(staging, "MACRO TIMING");
  });
}

std::vector<LefLibraryImportDiagnostic> buildDiagnostics(const Staging& staging)
{
  std::vector<LefLibraryImportDiagnostic> result;
  result.reserve(staging.diagnostics.size());
  for (const auto& [statement, count] : staging.diagnostics) {
    result.push_back(LefLibraryImportDiagnostic{.statement = statement, .occurrence_count = count});
  }
  std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) { return lhs.statement < rhs.statement; });
  return result;
}

}  // namespace

lef_detail::LibraryImport::LibraryImport(const TechStore& technology, LibraryStore& library, LefLibraryImportTiming& timing,
                                         bool technology_ready)
    : _state(new State{.technology = technology, .library = library, .timing = timing})
{
  ensureEmptyTarget(library);
  if (technology_ready) {
    bindTechnology(*_state);
  }
}

lef_detail::LibraryImport::~LibraryImport()
{
  if (_state->units && !_state->committed) {
    rollbackImport(_state->library);
  }
}

void lef_detail::LibraryImport::registerCallbacks()
{
  lefrSetSiteCbk(siteCallback);
  lefrSetMacroBeginCbk(macroBeginCallback);
  lefrSetMacroCbk(macroCallback);
  lefrSetMacroEndCbk(macroEndCallback);
  lefrSetPinCbk(pinCallback);
  lefrSetObstructionCbk(obstructionCallback);
  lefrSetDensityCbk(densityCallback);
  lefrSetTimingCbk(timingCallback);
}

void lef_detail::LibraryImport::readUnits(State& staging, double value)
{
  if (!std::isfinite(value) || value <= 0.0 || value > std::numeric_limits<int32_t>::max() || std::floor(value) != value) {
    throw std::runtime_error("LEF DATABASE MICRONS must be a positive integer");
  }
  const auto units = static_cast<int32_t>(value);
  if (staging.declared_units && *staging.declared_units != units) {
    throw std::runtime_error("conflicting LEF DATABASE MICRONS statements");
  }
  staging.declared_units = units;
}

void lef_detail::LibraryImport::finishFile()
{
  if (_state->current_master) {
    throw std::runtime_error("SI2 completed with an unterminated MACRO");
  }
  _state->file_site_names.clear();
}

std::vector<LefLibraryImportDiagnostic> lef_detail::LibraryImport::finish()
{
  auto& staging = *_state;
  const bool deferred = !staging.units;
  if (deferred) {
    bindTechnology(staging);
  }
  if (staging.declared_units && *staging.declared_units != *staging.units) {
    throw std::runtime_error("Library LEF DATABASE MICRONS conflicts with the Tech database");
  }
  if (deferred) {
    for (auto& entry : staging.pending) {
      if (const auto* site = std::get_if<size_t>(&entry)) {
        writeSite(staging, staging.sites[*site]);
      } else {
        writeMaster(staging, std::get<StagedMaster>(entry));
      }
    }
  }
  auto diagnostics = buildDiagnostics(staging);
  staging.committed = true;
  return diagnostics;
}

void LefLibraryImporter::import(const std::filesystem::path& file)
{
  const std::array files{file};
  import(std::span<const std::filesystem::path>(files));
}

void LefLibraryImporter::import(std::span<const std::filesystem::path> files)
{
  if (_used) {
    throw std::logic_error("direct LEF library importer is one-shot");
  }
  _used = true;
  if (files.empty()) {
    throw std::invalid_argument("direct LEF library importer requires at least one file");
  }
  _timing = {};
  lef_detail::LibraryImport library(_technology, _library, _timing, true);
  lef_detail::parseLefFiles(files, nullptr, &library, &_timing);
  _diagnostics = library.finish();
}

}  // namespace eccdb

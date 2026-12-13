#pragma once

// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "def/DefDesignExporter.h"
#include "def/detail/GzipDef.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <tuple>
#include <utility>
#include <vector>

#include <entt/container/dense_map.hpp>

#include "design/routing/view/DefPathState.h"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/non_default_rule/component/NonDefaultRuleComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/via/ViaComponents.h"
#include "antenna/AntennaService.h"
#include "tech/antenna/AntennaRuleTypes.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "library/site/model/SiteComponents.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/non_default_rule/model/NonDefaultRuleComponents.h"
#include "tech/via_master/model/ViaMasterComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"


namespace eccdb::def_detail {
class DefTextOutput
{
  class SmallBuffer
  {
   public:
    template <std::size_t Size>
    void append(const char (&text)[Size])
    {
      append(text, Size - 1u);
    }

    void append(const char* data, std::size_t size)
    {
      if (size > static_cast<std::size_t>(_storage.data() + _storage.size() - _end)) {
        throw std::runtime_error("DEF routing token exceeds formatting buffer");
      }
      std::memcpy(_end, data, size);
      _end += size;
    }

    template <typename Value>
      requires std::is_integral_v<Value>
    void appendInteger(Value value)
    {
      const auto result = std::to_chars(_end, _storage.data() + _storage.size(), value);
      if (result.ec != std::errc{}) throw std::runtime_error("failed to format DEF routing integer");
      _end = result.ptr;
    }

    [[nodiscard]] const char* data() const noexcept { return _storage.data(); }
    [[nodiscard]] std::size_t size() const noexcept { return static_cast<std::size_t>(_end - _storage.data()); }

   private:
    std::array<char, 128u> _storage{};
    char* _end = _storage.data();
  };

 public:
  explicit DefTextOutput(std::ostream& output) : _output(output) {}

  template <std::size_t Size>
  DefTextOutput& operator<<(const char (&text)[Size])
  {
    append(text, Size - 1u);
    return *this;
  }

  DefTextOutput& operator<<(const char* text)
  {
    append(text, std::strlen(text));
    return *this;
  }

  DefTextOutput& operator<<(std::string_view text)
  {
    append(text.data(), text.size());
    return *this;
  }

  DefTextOutput& operator<<(const std::string& text)
  {
    append(text.data(), text.size());
    return *this;
  }

  DefTextOutput& operator<<(char value)
  {
    append(&value, 1u);
    return *this;
  }

  template <typename Value>
    requires(std::is_integral_v<Value> && !std::is_same_v<std::remove_cv_t<Value>, char>)
  DefTextOutput& operator<<(Value value)
  {
    std::array<char, std::numeric_limits<std::make_unsigned_t<Value>>::digits10 + 4u> text{};
    const auto result = std::to_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{}) throw std::runtime_error("failed to format DEF integer");
    append(text.data(), static_cast<std::size_t>(result.ptr - text.data()));
    return *this;
  }

  template <typename Value>
    requires std::is_floating_point_v<Value>
  DefTextOutput& operator<<(Value value)
  {
    flush();
    _output << value;
    return *this;
  }

  void flush()
  {
    if (_size == 0u) return;
    _output.write(_buffer.data(), static_cast<std::streamsize>(_size));
    _size = 0u;
  }

  void writeRoutingPoint(Point point, const Point* previous, uint32_t flags, int32_t extension)
  {
    SmallBuffer text;
    if ((flags & DesignWirePointFlag::kVirtual) != 0u) text.append(" VIRTUAL");
    text.append(" ( ");
    if (previous != nullptr && point.x == previous->x) {
      text.append("* ");
      text.appendInteger(point.y);
    } else if (previous != nullptr && point.y == previous->y) {
      text.appendInteger(point.x);
      text.append(" *");
    } else {
      text.appendInteger(point.x);
      text.append(" ");
      text.appendInteger(point.y);
    }
    if ((flags & DesignWirePointFlag::kHasExtension) != 0u) {
      text.append(" ");
      text.appendInteger(extension);
    }
    text.append(" )");
    append(text.data(), text.size());
  }

  void writeRoutingRectangle(Rect rectangle)
  {
    SmallBuffer text;
    text.append(" RECT ( ");
    text.appendInteger(rectangle.ll_x);
    text.append(" ");
    text.appendInteger(rectangle.ll_y);
    text.append(" ");
    text.appendInteger(rectangle.ur_x);
    text.append(" ");
    text.appendInteger(rectangle.ur_y);
    text.append(" )");
    append(text.data(), text.size());
  }

  void writeRoutingViaMask(uint32_t top, uint32_t cut, uint32_t bottom)
  {
    SmallBuffer text;
    text.append(" MASK ");
    text.appendInteger(top);
    text.appendInteger(cut);
    text.appendInteger(bottom);
    append(text.data(), text.size());
  }

  void writeRoutingViaArray(uint32_t columns, uint32_t rows, int32_t step_x, int32_t step_y)
  {
    SmallBuffer text;
    text.append(" DO ");
    text.appendInteger(columns);
    text.append(" BY ");
    text.appendInteger(rows);
    text.append(" STEP ");
    text.appendInteger(step_x);
    text.append(" ");
    text.appendInteger(step_y);
    append(text.data(), text.size());
  }

 private:
  void append(const char* data, std::size_t size)
  {
    while (size != 0u) {
      if (_size == _buffer.size()) flush();
      const auto count = std::min(size, _buffer.size() - _size);
      std::memcpy(_buffer.data() + _size, data, count);
      data += count;
      size -= count;
      _size += count;
    }
  }

  std::ostream& _output;
  std::array<char, 64u * 1024u> _buffer{};
  std::size_t _size = 0u;
};

class DefNameCache
{
  template <typename Value>
  struct IndexedEntry
  {
    uint64_t packed = std::numeric_limits<uint64_t>::max();
    const Value* value = nullptr;
  };

 public:
  explicit DefNameCache(const DesignStore& design)
  {
    const auto& tech = design.techRegistry().registry();
    const auto layers = tech.view<const TechLayerInfo>();
    for (const auto entity : layers) {
      const auto index = static_cast<std::size_t>(entt::to_entity(entity));
      if (_layers.size() <= index) _layers.resize(index + 1u);
      _layers[index] = IndexedEntry<TechLayerInfo>{.packed = entt::to_integral(entity),
                                                   .value = &layers.get<const TechLayerInfo>(entity)};
    }
    const auto tech_vias = tech.view<const TechViaMaster>();
    for (const auto entity : tech_vias) {
      const auto index = static_cast<std::size_t>(entt::to_entity(entity));
      if (_tech_vias.size() <= index) _tech_vias.resize(index + 1u);
      _tech_vias[index] = IndexedEntry<std::string>{.packed = entt::to_integral(entity),
                                                    .value = &tech_vias.get<const TechViaMaster>(entity).name};
    }

    const auto design_vias = design.designRegistry().registry().view<const DesignVia>();
    for (const auto entity : design_vias) {
      _design_vias.emplace(static_cast<uint64_t>(entt::to_integral(entity)),
                           &design_vias.get<const DesignVia>(entity).name);
    }
  }

  [[nodiscard]] const TechLayerInfo& layerInfo(TechLayerId id) const
  {
    if (!id) throw std::logic_error("Design references an invalid Tech layer during DEF export");
    const auto entity = id.entity();
    const auto index = static_cast<std::size_t>(entt::to_entity(entity));
    if (index >= _layers.size() || _layers[index].packed != entt::to_integral(entity)
        || _layers[index].value == nullptr) {
      throw std::logic_error("Design references an invalid Tech layer during DEF export");
    }
    return *_layers[index].value;
  }

  [[nodiscard]] std::string_view layerName(TechRoutingLayerId id) const
  {
    return layerInfo(TechLayerId{id.entity()}).name;
  }

  [[nodiscard]] std::string_view techViaName(uint64_t reference) const
  {
    if (reference > std::numeric_limits<uint32_t>::max()) {
      throw std::logic_error("compact technology VIA reference exceeds uint32_t");
    }
    const auto entity = static_cast<TechEntity>(static_cast<uint32_t>(reference));
    const auto index = static_cast<std::size_t>(entt::to_entity(entity));
    if (index >= _tech_vias.size() || _tech_vias[index].packed != reference || _tech_vias[index].value == nullptr) {
      throw std::logic_error("Design references an invalid Tech VIA during DEF export");
    }
    return *_tech_vias[index].value;
  }

  [[nodiscard]] std::string_view designViaName(uint64_t reference) const
  {
    const auto found = _design_vias.find(reference);
    if (found == _design_vias.end()) {
      throw std::logic_error("Design references an invalid Design VIA during DEF export");
    }
    return *found->second;
  }

  [[nodiscard]] std::string_view viaName(TechViaMasterId id) const
  {
    if (!id) throw std::logic_error("Design references an invalid Tech VIA during DEF export");
    return techViaName(id.packed());
  }

  [[nodiscard]] std::string_view viaName(DesignViaId id) const
  {
    if (!id) throw std::logic_error("Design references an invalid Design VIA during DEF export");
    return designViaName(id.packed());
  }

  [[nodiscard]] std::string_view viaName(const DesignWireVia& via) const
  {
    if (via.tech_via) return viaName(via.tech_via);
    if (via.design_via) return viaName(via.design_via);
    throw std::logic_error("wire VIA reference is invalid");
  }

 private:
  std::vector<IndexedEntry<TechLayerInfo>> _layers;
  std::vector<IndexedEntry<std::string>> _tech_vias;
  entt::dense_map<uint64_t, const std::string*> _design_vias;
};

inline std::string_view orientationName(DesignOrientation orientation)
{
  switch (orientation) {
    case DesignOrientation::kN:
      return "N";
    case DesignOrientation::kS:
      return "S";
    case DesignOrientation::kE:
      return "E";
    case DesignOrientation::kW:
      return "W";
    case DesignOrientation::kFN:
      return "FN";
    case DesignOrientation::kFS:
      return "FS";
    case DesignOrientation::kFE:
      return "FE";
    case DesignOrientation::kFW:
      return "FW";
  }
  throw std::logic_error("invalid design orientation during DEF export");
}

inline std::string_view axisName(DesignAxis axis)
{
  return axis == DesignAxis::kX ? "X" : "Y";
}

inline void writeDefString(DefTextOutput& output, std::string_view value)
{
  output << '"';
  for (const char character : value) {
    if (character == '"' || character == '\\') {
      output << '\\';
    }
    output << character;
  }
  output << '"';
}

inline std::string_view placementName(DesignPlacementStatus status)
{
  switch (status) {
    case DesignPlacementStatus::kUnplaced:
      return "UNPLACED";
    case DesignPlacementStatus::kPlaced:
      return "PLACED";
    case DesignPlacementStatus::kFixed:
      return "FIXED";
    case DesignPlacementStatus::kCover:
      return "COVER";
  }
  throw std::logic_error("invalid placement status during DEF export");
}

inline std::string_view instanceSourceName(DesignInstanceSource source)
{
  switch (source) {
    case DesignInstanceSource::kNone:
      return {};
    case DesignInstanceSource::kNetlist:
      return "NETLIST";
    case DesignInstanceSource::kDist:
      return "DIST";
    case DesignInstanceSource::kUser:
      return "USER";
    case DesignInstanceSource::kTiming:
      return "TIMING";
  }
  throw std::logic_error("invalid instance source during DEF export");
}

inline std::string_view signalUseName(DesignSignalUse use)
{
  switch (use) {
    case DesignSignalUse::kNone:
      return {};
    case DesignSignalUse::kSignal:
      return "SIGNAL";
    case DesignSignalUse::kAnalog:
      return "ANALOG";
    case DesignSignalUse::kPower:
      return "POWER";
    case DesignSignalUse::kGround:
      return "GROUND";
    case DesignSignalUse::kClock:
      return "CLOCK";
    case DesignSignalUse::kTieOff:
      return "TIEOFF";
    case DesignSignalUse::kScan:
      return "SCAN";
    case DesignSignalUse::kReset:
      return "RESET";
  }
  throw std::logic_error("invalid signal use during DEF export");
}

inline std::string_view ioDirectionName(DesignBlockTermDirection direction)
{
  switch (direction) {
    case DesignBlockTermDirection::kNone:
      return {};
    case DesignBlockTermDirection::kInput:
      return "INPUT";
    case DesignBlockTermDirection::kOutput:
      return "OUTPUT";
    case DesignBlockTermDirection::kInOut:
      return "INOUT";
    case DesignBlockTermDirection::kFeedThru:
      return "FEEDTHRU";
  }
  throw std::logic_error("invalid IO direction during DEF export");
}

inline std::string_view nonDefaultRuleName(const DesignStore& design, TechNonDefaultRuleId id)
{
  const auto& registry = design.techRegistry().registry();
  if (!id || !registry.valid(id.entity()) || !registry.all_of<TechNonDefaultRule>(id.entity())) {
    throw std::logic_error("Design references an invalid Tech NONDEFAULTRULE during DEF export");
  }
  return registry.get<const TechNonDefaultRule>(id.entity()).name;
}

inline std::string_view nonDefaultRuleName(const DesignStore& design, DesignNonDefaultRuleId id)
{
  return design.routingStorage().nonDefaultRule(id).name;
}

inline std::string_view nonDefaultRuleName(const DesignStore& design, const DesignNet& net)
{
  if (net.design_non_default_rule) {
    return nonDefaultRuleName(design, net.design_non_default_rule);
  }
  return nonDefaultRuleName(design, net.non_default_rule);
}

inline std::string_view viaName(const DefNameCache& names, const DesignNdrViaRef& via)
{
  if (via.tech_via) {
    return names.viaName(via.tech_via);
  }
  return names.viaName(via.design_via);
}

inline std::string_view viaName(const DefNameCache& names, const DesignNetVia& via)
{
  if (via.tech_via) {
    return names.viaName(via.tech_via);
  }
  return names.viaName(via.design_via);
}

inline std::string_view pinViaName(const DefNameCache& names, const DesignPinVia& via)
{
  if (via.tech_via) {
    return names.viaName(via.tech_via);
  }
  return names.viaName(via.design_via);
}

inline void writePolygon(DefTextOutput& output, const std::vector<Point>& polygon)
{
  for (const auto point : polygon) {
    output << " ( " << point.x << ' ' << point.y << " )";
  }
}

inline void writeProperties(DefTextOutput& output, const std::vector<DesignProperty>& properties)
{
  if (properties.empty()) return;
  output << " + PROPERTY";
  for (const auto& property : properties) {
    output << ' ' << property.name << ' ';
    if (property.type == DesignPropertyType::kString) {
      writeDefString(output, property.value);
    } else {
      output << property.value;
    }
  }
}

inline void writeObjectProperties(DefTextOutput& output, const DesignStore& design, DesignEntity entity)
{
  const auto* properties = design.designRegistry().registry().try_get<DesignObjectProperties>(entity);
  if (properties != nullptr) writeProperties(output, properties->values);
}

inline void writePropertyDefinitions(DefTextOutput& output, const std::vector<DesignPropertyDefinition>& properties)
{
  if (properties.empty()) return;
  const auto number = [&](double value) {
    char buffer[64];
    const auto formatted = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::general);
    if (formatted.ec != std::errc{}) throw std::runtime_error("failed to format DEF property definition number");
    output << std::string_view(buffer, formatted.ptr - buffer);
  };
  output << "PROPERTYDEFINITIONS\n";
  for (const auto& property : properties) {
    output << "  " << property.object_type << ' ' << property.name << ' ';
    if (property.type == DesignPropertyType::kInteger) output << "INTEGER";
    if (property.type == DesignPropertyType::kReal) output << "REAL";
    if (property.type == DesignPropertyType::kString) output << (property.name_map_string ? "NAMEMAPSTRING" : "STRING");
    if (property.range) {
      output << " RANGE ";
      number(property.range->first);
      output << ' ';
      number(property.range->second);
    }
    if (property.number) {
      output << ' ';
      number(*property.number);
    }
    if (property.text) {
      output << ' ';
      if (property.name_map_string) output << *property.text;
      else writeDefString(output, *property.text);
    }
    output << " ;\n";
  }
  output << "END PROPERTYDEFINITIONS\n\n";
}

inline void writePinShapeOptions(DefTextOutput& output, uint32_t flags, uint32_t mask, int32_t spacing, int32_t design_rule_width)
{
  if ((flags & DesignPinShapeFlag::kHasMask) != 0u) {
    output << " MASK " << mask;
  }
  if ((flags & DesignPinShapeFlag::kHasSpacing) != 0u) {
    output << " SPACING " << spacing;
  } else if ((flags & DesignPinShapeFlag::kHasDesignRuleWidth) != 0u) {
    output << " DESIGNRULEWIDTH " << design_rule_width;
  }
}

inline void writeBlockPin(DefTextOutput& output, const DefNameCache& names, const DesignBlockPin& pin)
{
  if ((pin.flags & DesignBlockPinFlag::kExplicit) != 0u) {
    output << "\n  + PORT";
  }
  for (const auto& rectangle : pin.rectangles) {
    output << "\n    + LAYER " << names.layerInfo(rectangle.layer).name;
    writePinShapeOptions(output, rectangle.flags, rectangle.mask, rectangle.spacing, rectangle.design_rule_width);
    output << " ( " << rectangle.rectangle.ll_x << ' ' << rectangle.rectangle.ll_y << " ) ( " << rectangle.rectangle.ur_x << ' '
           << rectangle.rectangle.ur_y << " )";
  }
  for (const auto& polygon : pin.polygons) {
    output << "\n    + POLYGON " << names.layerInfo(polygon.layer).name;
    writePinShapeOptions(output, polygon.flags, polygon.mask, polygon.spacing, polygon.design_rule_width);
    writePolygon(output, polygon.points);
  }
  for (const auto& via : pin.vias) {
    output << "\n    + VIA " << pinViaName(names, via);
    if ((via.flags & DesignPinViaFlag::kHasMask) != 0u) {
      output << " MASK " << via.top_mask << via.cut_mask << via.bottom_mask;
    }
    output << " ( " << via.origin.x << ' ' << via.origin.y << " )";
  }
  if ((pin.flags & DesignBlockPinFlag::kHasPlacement) != 0u) {
    output << "\n    + " << placementName(pin.placement_status);
    if (pin.placement_status != DesignPlacementStatus::kUnplaced) {
      output << " ( " << pin.origin.x << ' ' << pin.origin.y << " ) " << orientationName(pin.orientation);
    }
  }
}

inline int32_t defAntennaInteger(double value, AntennaMetric metric)
{
  if (!std::isfinite(value) || std::floor(value) != value
      || value < static_cast<double>(std::numeric_limits<int32_t>::min())
      || value > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    throw std::logic_error("DEF antenna value is not an int32 for metric " + std::to_string(static_cast<unsigned>(metric)));
  }
  return static_cast<int32_t>(value);
}

inline void writeDefAntennaLayerValue(DefTextOutput& output, std::string_view keyword, const AntennaLayerValue& value)
{
  const bool requires_layer = keyword == "ANTENNAPINMAXAREACAR" || keyword == "ANTENNAPINMAXSIDEAREACAR"
                              || keyword == "ANTENNAPINMAXCUTCAR";
  if (requires_layer && value.layer.empty()) {
    throw std::logic_error(std::string(keyword) + " requires a layer in DEF 5.8");
  }
  output << "\n  + " << keyword << ' ' << defAntennaInteger(value.value, value.metric);
  if (!value.layer.empty()) {
    output << " LAYER " << value.layer;
  }
}

inline void writeDefAntennaValue(DefTextOutput& output, std::string_view keyword, const AntennaValue& value)
{
  const AntennaLayerValue layer_value{.metric = value.metric, .flags = value.flags, .layer = {}, .value = value.value};
  writeDefAntennaLayerValue(output, keyword, layer_value);
}

inline void writeDefAntennaModelValue(DefTextOutput& output, const AntennaLayerValue& value)
{
  switch (value.metric) {
    case AntennaMetric::kGateArea:
      writeDefAntennaLayerValue(output, "ANTENNAPINGATEAREA", value);
      return;
    case AntennaMetric::kMaxAreaCar:
      writeDefAntennaLayerValue(output, "ANTENNAPINMAXAREACAR", value);
      return;
    case AntennaMetric::kMaxSideAreaCar:
      writeDefAntennaLayerValue(output, "ANTENNAPINMAXSIDEAREACAR", value);
      return;
    case AntennaMetric::kMaxCutCar:
      writeDefAntennaLayerValue(output, "ANTENNAPINMAXCUTCAR", value);
      return;
    default:
      return;
  }
}

inline void writeDefAntennaModelValue(DefTextOutput& output, const AntennaValue& value)
{
  switch (value.metric) {
    case AntennaMetric::kGateArea:
      writeDefAntennaValue(output, "ANTENNAPINGATEAREA", value);
      return;
    case AntennaMetric::kMaxAreaCar:
      writeDefAntennaValue(output, "ANTENNAPINMAXAREACAR", value);
      return;
    case AntennaMetric::kMaxSideAreaCar:
      writeDefAntennaValue(output, "ANTENNAPINMAXSIDEAREACAR", value);
      return;
    case AntennaMetric::kMaxCutCar:
      writeDefAntennaValue(output, "ANTENNAPINMAXCUTCAR", value);
      return;
    default:
      return;
  }
}

inline void writeBlockTermAntenna(DefTextOutput& output, const DesignBlockTermAntenna& antenna)
{
  for (const auto& value : antenna.values) {
    switch (value.metric) {
      case AntennaMetric::kPartialMetalArea:
        writeDefAntennaValue(output, "ANTENNAPINPARTIALMETALAREA", value);
        break;
      case AntennaMetric::kPartialMetalSideArea:
        writeDefAntennaValue(output, "ANTENNAPINPARTIALMETALSIDEAREA", value);
        break;
      case AntennaMetric::kPartialCutArea:
        writeDefAntennaValue(output, "ANTENNAPINPARTIALCUTAREA", value);
        break;
      case AntennaMetric::kDiffArea:
        writeDefAntennaValue(output, "ANTENNAPINDIFFAREA", value);
        break;
      default:
        break;
    }
  }
  for (const auto& value : antenna.layer_values) {
    switch (value.metric) {
      case AntennaMetric::kPartialMetalArea:
        writeDefAntennaLayerValue(output, "ANTENNAPINPARTIALMETALAREA", value);
        break;
      case AntennaMetric::kPartialMetalSideArea:
        writeDefAntennaLayerValue(output, "ANTENNAPINPARTIALMETALSIDEAREA", value);
        break;
      case AntennaMetric::kPartialCutArea:
        writeDefAntennaLayerValue(output, "ANTENNAPINPARTIALCUTAREA", value);
        break;
      case AntennaMetric::kDiffArea:
        writeDefAntennaLayerValue(output, "ANTENNAPINDIFFAREA", value);
        break;
      default:
        break;
    }
  }
  for (const auto& model : antenna.models) {
    output << "\n  + ANTENNAMODEL " << (model.oxide.empty() ? std::string_view{"OXIDE1"} : std::string_view{model.oxide});
    for (const auto& value : model.values) {
      writeDefAntennaModelValue(output, value);
    }
    for (const auto& value : model.layer_values) {
      writeDefAntennaModelValue(output, value);
    }
    // DEF PIN antenna models currently have integer layer-qualified values.
    // Ignore future LEF-only values here rather than emitting invalid DEF.
  }
}

void writeFloorplanGrid(DefTextOutput& output, const DesignStore& design, const DefNameCache& names);
void writeFloorplanSections(DefTextOutput& output, const DefNameCache& names, const DesignStore& design,
                            const DefFloorplanExtensions& extensions, const std::vector<DesignInstanceId>& instances,
                            const std::vector<DesignRegionId>& regions,
                            const entt::dense_map<uint64_t, std::string>& inline_region_names);
void writeViasAndNonDefaultRules(DefTextOutput& output, const DesignStore& design, const DefNameCache& names);
void writeNets(DefTextOutput& output, const DesignStore& design, const DefNameCache& names);

}  // namespace eccdb::def_detail

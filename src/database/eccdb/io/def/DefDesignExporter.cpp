// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "def/DefDesignExporter.h"

#include <algorithm>
#include <cmath>
#include <entt/container/dense_map.hpp>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "antenna/AntennaService.h"
#include "def/detail/DefExportWriter.h"
#include "def/detail/GzipDef.h"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "geometry/GeometryRegistry.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/site/model/SiteComponents.h"
#include "tech/common/AntennaRuleTypes.h"

namespace eccdb {

namespace def_detail {

namespace {

void writeDefString(DefTextOutput& output, std::string_view value)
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

}  // namespace

void writeProperties(DefTextOutput& output, const std::vector<DesignProperty>& properties)
{
  if (properties.empty())
    return;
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

void writeObjectProperties(DefTextOutput& output, const DesignStore& design, DesignEntity entity)
{
  const auto* properties = design.designRegistry().registry().try_get<DesignObjectProperties>(entity);
  if (properties != nullptr)
    writeProperties(output, properties->values);
}

}  // namespace def_detail

namespace {

using namespace def_detail;

std::string_view axisName(DesignAxis axis)
{
  return axis == DesignAxis::kX ? "X" : "Y";
}

std::string_view placementName(DesignPlacementStatus status)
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

std::string_view instanceSourceName(DesignInstanceSource source)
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

std::string_view ioDirectionName(DesignIoPinDirection direction)
{
  switch (direction) {
    case DesignIoPinDirection::kNone:
      return {};
    case DesignIoPinDirection::kInput:
      return "INPUT";
    case DesignIoPinDirection::kOutput:
      return "OUTPUT";
    case DesignIoPinDirection::kInOut:
      return "INOUT";
    case DesignIoPinDirection::kFeedThru:
      return "FEEDTHRU";
  }
  throw std::logic_error("invalid IO direction during DEF export");
}

std::string_view pinViaName(const DefNameCache& names, const DesignPinVia& via)
{
  if (via.tech_via) {
    return names.viaName(via.tech_via);
  }
  return names.viaName(via.design_via);
}

void writePropertyDefinitions(DefTextOutput& output, const std::vector<DesignPropertyDefinition>& properties)
{
  if (properties.empty())
    return;
  const auto number = [&](double value) {
    char buffer[64];
    const auto formatted = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::general);
    if (formatted.ec != std::errc{})
      throw std::runtime_error("failed to format DEF property definition number");
    output << std::string_view(buffer, formatted.ptr - buffer);
  };
  output << "PROPERTYDEFINITIONS\n";
  for (const auto& property : properties) {
    output << "  " << property.object_type << ' ' << property.name << ' ';
    if (property.type == DesignPropertyType::kInteger)
      output << "INTEGER";
    if (property.type == DesignPropertyType::kReal)
      output << "REAL";
    if (property.type == DesignPropertyType::kString)
      output << (property.name_map_string ? "NAMEMAPSTRING" : "STRING");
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
      if (property.name_map_string)
        output << *property.text;
      else
        writeDefString(output, *property.text);
    }
    output << " ;\n";
  }
  output << "END PROPERTYDEFINITIONS\n\n";
}

void writePinShapeOptions(DefTextOutput& output, uint32_t flags, uint32_t mask, int32_t spacing, int32_t design_rule_width)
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

void writeBlockPin(DefTextOutput& output, const DefNameCache& names, const GeometryRegistry& geometry, const DesignBlockPin& pin)
{
  if ((pin.flags & DesignIoPinPortFlag::kExplicit) != 0u) {
    output << "\n  + PORT";
  }
  for (const auto id : pin.rectangles) {
    const auto& rectangle = geometry.get<DesignPinRectangle>(id);
    output << "\n    + LAYER " << names.layerInfo(rectangle.layer).name;
    writePinShapeOptions(output, rectangle.flags, rectangle.mask, rectangle.spacing, rectangle.design_rule_width);
    output << " ( " << rectangle.rectangle.ll_x << ' ' << rectangle.rectangle.ll_y << " ) ( " << rectangle.rectangle.ur_x << ' '
           << rectangle.rectangle.ur_y << " )";
  }
  for (const auto id : pin.polygons) {
    const auto& polygon = geometry.get<DesignPinPolygon>(id);
    output << "\n    + POLYGON " << names.layerInfo(polygon.layer).name;
    writePinShapeOptions(output, polygon.flags, polygon.mask, polygon.spacing, polygon.design_rule_width);
    writePolygon(output, polygon.points);
  }
  for (const auto id : pin.vias) {
    const auto& via = geometry.get<DesignPinVia>(id);
    output << "\n    + VIA " << pinViaName(names, via);
    if ((via.flags & DesignPinViaFlag::kHasMask) != 0u) {
      output << " MASK " << via.top_mask << via.cut_mask << via.bottom_mask;
    }
    output << " ( " << via.origin.x << ' ' << via.origin.y << " )";
  }
  if ((pin.flags & DesignIoPinPortFlag::kHasPlacement) != 0u) {
    output << "\n    + " << placementName(pin.placement_status);
    if (pin.placement_status != DesignPlacementStatus::kUnplaced) {
      output << " ( " << pin.origin.x << ' ' << pin.origin.y << " ) " << orientationName(pin.orientation);
    }
  }
}

int32_t defAntennaInteger(double value, AntennaMetric metric)
{
  if (!std::isfinite(value) || std::floor(value) != value || value < static_cast<double>(std::numeric_limits<int32_t>::min())
      || value > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    throw std::logic_error("DEF antenna value is not an int32 for metric " + std::to_string(static_cast<unsigned>(metric)));
  }
  return static_cast<int32_t>(value);
}

void writeDefAntennaLayerValue(DefTextOutput& output, std::string_view keyword, const AntennaLayerValue& value)
{
  const bool requires_layer
      = keyword == "ANTENNAPINMAXAREACAR" || keyword == "ANTENNAPINMAXSIDEAREACAR" || keyword == "ANTENNAPINMAXCUTCAR";
  if (requires_layer && value.layer.empty()) {
    throw std::logic_error(std::string(keyword) + " requires a layer in DEF 5.8");
  }
  output << "\n  + " << keyword << ' ' << defAntennaInteger(value.value, value.metric);
  if (!value.layer.empty()) {
    output << " LAYER " << value.layer;
  }
}

void writeDefAntennaValue(DefTextOutput& output, std::string_view keyword, const AntennaValue& value)
{
  const AntennaLayerValue layer_value{.metric = value.metric, .flags = value.flags, .layer = {}, .value = value.value};
  writeDefAntennaLayerValue(output, keyword, layer_value);
}

void writeDefAntennaModelValue(DefTextOutput& output, const AntennaLayerValue& value)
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

void writeDefAntennaModelValue(DefTextOutput& output, const AntennaValue& value)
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

void writeBlockTermAntenna(DefTextOutput& output, const DesignBlockTermAntenna& antenna)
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

}  // namespace

void DefDesignExporter::write(std::ostream& stream) const
{
  if (!stream) {
    throw std::invalid_argument("DEF output stream is not writable");
  }
  DefTextOutput output(stream);
  const DefNameCache names(_design);
  const auto& geometry = _design.geometryRegistry();
  const auto& global = _design.globalStorage();
  if (!global.hasInfo() || !global.hasDieArea()) {
    throw std::logic_error("DEF export requires DesignInfo and DieArea");
  }
  const auto& info = global.info();
  output << "VERSION 5.8 ;\n";
  output << "DIVIDERCHAR \"" << info.divider_character << "\" ;\n";
  output << "BUSBITCHARS \"" << info.bus_bit_characters << "\" ;\n";
  output << "DESIGN " << info.name << " ;\n";
  output << "UNITS DISTANCE MICRONS " << info.database_units_per_micron << " ;\n\n";

  const DefFloorplanExtensions empty_extensions;
  const auto* stored_extensions = _design.floorplanStorage().defExtensions();
  const auto& extensions = stored_extensions ? *stored_extensions : empty_extensions;
  writePropertyDefinitions(output, extensions.property_definitions);

  output << "DIEAREA";
  for (const auto point : global.dieBoundary()) {
    output << " ( " << point.x << ' ' << point.y << " )";
  }
  output << " ;\n\n";

  const auto& floorplan = _design.floorplanStorage();
  const auto& library = _design.libraryRegistry().registry();
  for (const auto id : floorplan.rows()) {
    const auto& row = floorplan.row(id);
    const auto& site = library.get<const LibrarySite>(row.site.entity());
    output << "ROW " << row.name << ' ' << site.name << ' ' << row.origin.x << ' ' << row.origin.y << ' '
           << orientationName(row.orientation);
    if ((row.flags & DesignRowFlag::kHasDo) != 0u) {
      output << " DO " << row.repeat_count_x << " BY " << row.repeat_count_y;
      if ((row.flags & DesignRowFlag::kHasStep) != 0u) {
        output << " STEP " << row.step_x << ' ' << row.step_y;
      }
    }
    writeProperties(output, row.properties);
    output << " ;\n";
  }
  auto track_grids = floorplan.trackGrids();
  const auto track_key = [&](DesignTrackGridId id) {
    const auto& grid = floorplan.trackGrid(id);
    std::string layers;
    for (const auto layer : grid.layers) {
      layers.append(names.layerName(layer));
      layers.push_back('\0');
    }
    return std::tuple{std::move(layers), static_cast<uint8_t>(grid.axis), grid.start, grid.track_count, grid.step, grid.flags, grid.mask};
  };
  std::sort(track_grids.begin(), track_grids.end(),
            [&](DesignTrackGridId lhs, DesignTrackGridId rhs) { return track_key(lhs) < track_key(rhs); });
  for (const auto id : track_grids) {
    const auto& grid = floorplan.trackGrid(id);
    output << "TRACKS " << axisName(grid.axis) << ' ' << grid.start << " DO " << grid.track_count << " STEP " << grid.step;
    if ((grid.flags & DesignTrackGridFlag::kHasMask) != 0u) {
      output << " MASK " << grid.mask;
      if ((grid.flags & DesignTrackGridFlag::kSameMask) != 0u) {
        output << " SAMEMASK";
      }
    }
    if (!grid.layers.empty()) {
      output << " LAYER";
      for (const auto layer : grid.layers) {
        output << ' ' << names.layerName(layer);
      }
    }
    output << " ;\n";
  }
  auto gcell_grids = floorplan.gcellGrids();
  std::sort(gcell_grids.begin(), gcell_grids.end(), [&](DesignGCellGridId lhs, DesignGCellGridId rhs) {
    const auto& left = floorplan.gcellGrid(lhs);
    const auto& right = floorplan.gcellGrid(rhs);
    return std::tie(left.axis, left.start, left.line_count, left.step) < std::tie(right.axis, right.start, right.line_count, right.step);
  });
  for (const auto id : gcell_grids) {
    const auto& grid = floorplan.gcellGrid(id);
    output << "GCELLGRID " << axisName(grid.axis) << ' ' << grid.start << " DO " << grid.line_count << " STEP " << grid.step << " ;\n";
  }
  output << '\n';

  writeViasAndNonDefaultRules(output, _design, names);

  const auto& netlist = _design.netlistStorage();
  const auto& constraints = _design.constraintStorage();
  // AntennaService exposes the optional term component without coupling the
  // DEF writer to EnTT storage.
  const AntennaService antenna_service(_design);
  const auto instances = netlist.instances();
  const auto regions = constraints.regions();

  // COMPONENT inline REGION boxes are obsolete in DEF 5.5 and later. Keep
  // the output valid at 5.8 by normalizing each one to an export-only FENCE
  // region; the canonical DesignInstance remains unchanged.
  entt::dense_map<std::string, bool> used_region_names;
  used_region_names.reserve(regions.size() + instances.size());
  for (const auto id : regions) {
    used_region_names.emplace(constraints.region(id).name, true);
  }
  entt::dense_map<uint64_t, std::string> inline_region_names;
  inline_region_names.reserve(instances.size());
  for (const auto id : instances) {
    const auto& instance = netlist.instance(id);
    if ((instance.flags & DesignInstanceFlag::kHasRegionBounds) == 0u) {
      continue;
    }
    const std::string base = "__ECCDB_INLINE_REGION_" + std::to_string(id.packed());
    std::string name = base;
    std::size_t suffix = 0u;
    while (!used_region_names.emplace(name, true).second) {
      name = base + '_' + std::to_string(++suffix);
    }
    inline_region_names.emplace(id.packed(), std::move(name));
  }

  if (!instances.empty()) {
    output << "COMPONENTS " << instances.size() << " ;\n";
    for (const auto id : instances) {
      const auto& instance = netlist.instance(id);
      const auto& master = library.get<const LibraryCellMaster>(instance.master.entity());
      output << "- " << instance.name << ' ' << master.name;
      if (const auto source = instanceSourceName(instance.source); !source.empty()) {
        output << "\n  + SOURCE " << source;
      }
      if ((instance.flags & DesignInstanceFlag::kHasWeight) != 0u) {
        output << "\n  + WEIGHT " << instance.weight;
      }
      if ((instance.flags & DesignInstanceFlag::kHasRegion) != 0u) {
        output << "\n  + REGION " << constraints.region(instance.region).name;
      } else if ((instance.flags & DesignInstanceFlag::kHasRegionBounds) != 0u) {
        output << "\n  + REGION " << inline_region_names.at(id.packed());
      }
      if ((instance.flags & DesignInstanceFlag::kHasHalo) != 0u) {
        output << "\n  + HALO";
        if ((instance.flags & DesignInstanceFlag::kHaloSoft) != 0u) {
          output << " SOFT";
        }
        output << ' ' << instance.halo.left << ' ' << instance.halo.bottom << ' ' << instance.halo.right << ' ' << instance.halo.top;
      }
      if ((instance.flags & DesignInstanceFlag::kHasRouteHalo) != 0u) {
        output << "\n  + ROUTEHALO " << instance.route_halo.distance << ' ' << names.layerName(instance.route_halo.min_layer) << ' '
               << names.layerName(instance.route_halo.max_layer);
      }
      output << "\n  + " << placementName(instance.placement_status);
      if (instance.placement_status != DesignPlacementStatus::kUnplaced) {
        output << " ( " << instance.origin.x << ' ' << instance.origin.y << " ) " << orientationName(instance.orientation);
      }
      writeObjectProperties(output, _design, id.entity());
      output << "\n  ;\n";
    }
    output << "END COMPONENTS\n\n";
  }

  const auto io_pins = netlist.ioPins();
  if (!io_pins.empty()) {
    output << "PINS " << io_pins.size() << " ;\n";
    for (const auto id : io_pins) {
      const auto& pin = netlist.ioPin(id);
      output << "- " << pin.name;
      const auto pin_net = pin.net ? pin.net : pin.special_net;
      if (!pin_net) {
        throw std::logic_error("DEF PIN must reference a regular or special NET");
      }
      output << "\n  + NET " << netlist.net(pin_net).name;
      if ((pin.flags & DesignIoPinFlag::kSpecial) != 0u) {
        output << "\n  + SPECIAL";
      }
      if (const auto direction = ioDirectionName(pin.direction); !direction.empty()) {
        output << "\n  + DIRECTION " << direction;
      }
      if (const auto use = signalUseName(pin.use); !use.empty()) {
        output << "\n  + USE " << use;
      }
      for (const auto block_pin : netlist.blockPins(id)) {
        writeBlockPin(output, names, geometry, netlist.blockPin(block_pin));
      }
      if (const auto* antenna = antenna_service.blockTermAntenna(id); antenna != nullptr) {
        writeBlockTermAntenna(output, *antenna);
      }
      output << "\n  ;\n";
    }
    output << "END PINS\n\n";
  }

  writeFloorplanSections(output, _design, names, extensions, instances, regions, inline_region_names);
  writeNets(output, _design, names);
  if (!extensions.pin_properties.empty()) {
    output << "PINPROPERTIES " << extensions.pin_properties.size() << " ;\n";
    for (const auto& pin : extensions.pin_properties) {
      output << "- " << pin.instance << ' ' << pin.pin;
      writeProperties(output, pin.properties.values);
      output << " ;\n";
    }
    output << "END PINPROPERTIES\n\n";
  }
  output << "END DESIGN\n";
  output.flush();
  if (!stream) {
    throw std::runtime_error("failed to write DEF output stream");
  }
}

std::string DefDesignExporter::exportText() const
{
  std::ostringstream output;
  write(output);
  return std::move(output).str();
}

void DefDesignExporter::write(const std::filesystem::path& file) const
{
  if (file.empty()) {
    throw std::invalid_argument("DEF output path must not be empty");
  }
  if (def_detail::hasGzipExtension(file)) {
    def_detail::writeGzipDef(*this, file);
    return;
  }
  std::ofstream output(file, std::ios::binary | std::ios::trunc);
  if (!output) {
    throw std::runtime_error("cannot open DEF output file: " + file.string());
  }
  try {
    write(output);
    output.flush();
  } catch (const std::runtime_error&) {
    throw std::runtime_error("failed to write DEF output file: " + file.string());
  }
  if (!output) {
    throw std::runtime_error("failed to write DEF output file: " + file.string());
  }
}

}  // namespace eccdb

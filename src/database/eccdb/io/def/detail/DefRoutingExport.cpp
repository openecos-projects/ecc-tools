#include "def/detail/DefExportWriter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "design/constraint/model/ConstraintComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/non_default_rule/component/NonDefaultRuleComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/view/DefPathState.h"
#include "design/routing/via/ViaComponents.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "tech/antenna/AntennaRuleTypes.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/non_default_rule/model/NonDefaultRuleComponents.h"
#include "tech/via_master/model/ViaMasterComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

namespace eccdb::def_detail {
namespace {
std::string_view netSourceName(DesignNetSource source)
{
  switch (source) {
    case DesignNetSource::kNone:
      return {};
    case DesignNetSource::kNetlist:
      return "NETLIST";
    case DesignNetSource::kDist:
      return "DIST";
    case DesignNetSource::kUser:
      return "USER";
    case DesignNetSource::kTiming:
      return "TIMING";
    case DesignNetSource::kTest:
      return "TEST";
  }
  throw std::logic_error("invalid net source during DEF export");
}

std::string_view netPatternName(DesignNetPattern pattern)
{
  switch (pattern) {
    case DesignNetPattern::kNone:
      return {};
    case DesignNetPattern::kBalanced:
      return "BALANCED";
    case DesignNetPattern::kSteiner:
      return "STEINER";
    case DesignNetPattern::kTrunk:
      return "TRUNK";
    case DesignNetPattern::kWiredLogic:
      return "WIREDLOGIC";
  }
  throw std::logic_error("invalid net pattern during DEF export");
}

std::string_view wireStatusName(DesignWireStatus status)
{
  switch (status) {
    case DesignWireStatus::kRouted:
      return "ROUTED";
    case DesignWireStatus::kFixed:
      return "FIXED";
    case DesignWireStatus::kCover:
      return "COVER";
    case DesignWireStatus::kShield:
      return "SHIELD";
    case DesignWireStatus::kNoShield:
      return "NOSHIELD";
  }
  throw std::logic_error("invalid wire status during DEF export");
}

void writeNetGeometryPrefix(DefTextOutput& output, DesignWireStatus status, std::string_view shield_net, uint32_t flags,
                            std::string_view shape)
{
  output << "\n  + " << wireStatusName(status);
  if (status == DesignWireStatus::kShield) {
    output << ' ' << shield_net;
  }
  if ((flags & DesignNetGeometryFlag::kHasShape) != 0u) {
    output << " + SHAPE " << shape;
  }
}

void writeNetGeometry(DefTextOutput& output, const DefNameCache& names, std::span<const DesignNetGeometryRecord> records)
{
  for (const auto& record : records) {
    std::visit([&](const auto& value) {
      using Value = std::remove_cvref_t<decltype(value)>;
      writeNetGeometryPrefix(output, value.route_status, value.shield_net, value.flags, value.shape);
      if (value.flags & DesignNetGeometryFlag::kHasMask) {
        if constexpr (std::is_same_v<Value, DesignNetVia>) {
          output << " + MASK " << value.top_mask << value.cut_mask << value.bottom_mask;
        } else {
          output << " + MASK " << value.mask;
        }
      }
      if constexpr (std::is_same_v<Value, DesignNetRectangle>) {
        output << " + RECT " << names.layerName(value.layer) << " ( " << value.rectangle.ll_x << ' ' << value.rectangle.ll_y
               << " ) ( " << value.rectangle.ur_x << ' ' << value.rectangle.ur_y << " )";
      } else if constexpr (std::is_same_v<Value, DesignNetPolygon>) {
        output << " + POLYGON " << names.layerName(value.layer);
        writePolygon(output, value.points);
      } else {
        output << " + VIA " << viaName(names, value) << ' ' << orientationName(value.orientation);
        for (const auto origin : value.origins) output << " ( " << origin.x << ' ' << origin.y << " )";
      }
    }, record.shape);
  }
}

void writeNetOptions(DefTextOutput& output, const DefNameCache& names, const DesignNetOptions& options)
{
  if ((options.flags & DesignNetOptionsFlag::kHasOriginal) != 0u) {
    output << "\n  + ORIGINAL " << options.original;
  }
  if ((options.flags & DesignNetOptionsFlag::kHasPattern) != 0u) {
    output << "\n  + PATTERN " << netPatternName(options.pattern);
  }
  if ((options.flags & DesignNetOptionsFlag::kHasEstimatedCapacitance) != 0u) {
    output << "\n  + ESTCAP " << options.estimated_capacitance;
  }
  if ((options.flags & DesignNetOptionsFlag::kHasFrequency) != 0u) {
    output << "\n  + FREQUENCY " << options.frequency;
  }
  if ((options.flags & DesignNetOptionsFlag::kHasXTalk) != 0u) {
    output << "\n  + XTALK " << options.xtalk;
  }
  if ((options.flags & DesignNetOptionsFlag::kHasStyle) != 0u) {
    output << "\n  + STYLE " << options.style;
  }
  if ((options.flags & DesignNetOptionsFlag::kHasVoltage) != 0u) {
    output << "\n  + VOLTAGE " << options.voltage;
  }
  for (const auto& rule : options.spacing_rules) {
    output << "\n  + SPACING " << names.layerName(rule.layer) << ' ' << rule.spacing;
    if ((rule.flags & DesignNetSpacingRuleFlag::kHasRange) != 0u) {
      output << " RANGE " << rule.range_left << ' ' << rule.range_right;
    }
  }
}

int32_t relativeCoordinate(int32_t coordinate, int32_t anchor, const char* field)
{
  const int64_t result = static_cast<int64_t>(coordinate) - anchor;
  if (result < std::numeric_limits<int32_t>::min() || result > std::numeric_limits<int32_t>::max()) {
    throw std::overflow_error(std::string("DEF route ") + field + " exceeds int32 relative-coordinate range");
  }
  return static_cast<int32_t>(result);
}

Rect relativeRouteRectangle(Rect rectangle, Point anchor)
{
  return {.ll_x = relativeCoordinate(rectangle.ll_x, anchor.x, "RECT lower-left x"),
          .ll_y = relativeCoordinate(rectangle.ll_y, anchor.y, "RECT lower-left y"),
          .ur_x = relativeCoordinate(rectangle.ur_x, anchor.x, "RECT upper-right x"),
          .ur_y = relativeCoordinate(rectangle.ur_y, anchor.y, "RECT upper-right y")};
}

void writeShapePathHeader(DefTextOutput& output, const DefNameCache& names, const DesignRouteShape& shape,
                          const DesignRouteShapeAttributes* attributes, bool first, bool special)
{
  constexpr uint32_t kShapeValueFlags = DesignWirePathFlag::kHasWidth | DesignWirePathFlag::kHasMask
                                         | DesignWirePathFlag::kHasTaperRule | DesignWirePathFlag::kHasShape
                                         | DesignWirePathFlag::kHasStyle;
  if ((shape.flags & kShapeValueFlags) != 0u && attributes == nullptr) {
    throw std::logic_error("route Shape has value flags but no attributes during DEF export");
  }
  const DesignWirePathExtra empty_attributes;
  const auto& extra = attributes == nullptr ? empty_attributes : *attributes;
  output << (first ? " " : " NEW ") << names.layerName(shape.layer);
  const bool has_width = (shape.flags & DesignWirePathFlag::kHasWidth) != 0u;
  if (special != has_width) {
    throw std::logic_error("SPECIALNET paths require WIDTH and regular NET paths must use layer/NDR width");
  }
  if (has_width) {
    output << ' ' << extra.width;
  }
  if (!special && (shape.flags & DesignWirePathFlag::kTaper) != 0u) {
    output << " TAPER";
  }
  if (!special && (shape.flags & DesignWirePathFlag::kHasTaperRule) != 0u) {
    output << " TAPERRULE " << extra.taper_rule;
  }
  if ((shape.flags & DesignWirePathFlag::kHasShape) != 0u) {
    if (!special) {
      throw std::logic_error("regular NET path cannot contain SPECIALNET SHAPE");
    }
    output << " + SHAPE " << extra.shape;
  }
  if ((shape.flags & DesignWirePathFlag::kHasStyle) != 0u) {
    output << (special ? " + STYLE " : " STYLE ") << extra.style;
  }
}

void writeShapePathFirstPointOptions(DefTextOutput& output, const DesignRouteShape& shape,
                                    const DesignRouteShapeAttributes* attributes, bool special)
{
  const DesignWirePathExtra empty_attributes;
  const auto& extra = attributes == nullptr ? empty_attributes : *attributes;
  if (special && (shape.flags & DesignWirePathFlag::kTaper) != 0u) {
    output << " TAPER";
  }
  if (special && (shape.flags & DesignWirePathFlag::kHasTaperRule) != 0u) {
    output << " TAPERRULE " << extra.taper_rule;
  }
}

void writeShapeVia(DefTextOutput& output, const DefNameCache& names, const DesignWireVia& via)
{
  if ((via.flags & DesignWireViaFlag::kHasMask) != 0u) {
    output.writeRoutingViaMask(via.top_mask, via.cut_mask, via.bottom_mask);
  }
  output << ' ' << names.viaName(via);
  if (via.orientation != DesignOrientation::kN) {
    output << ' ' << orientationName(via.orientation);
  }
  if ((via.flags & DesignWireViaFlag::kHasArray) != 0u) {
    output.writeRoutingViaArray(via.columns, via.rows, via.step_x, via.step_y);
  }
}

class ShapePathWriter
{
 public:
  ShapePathWriter(DefTextOutput& output, const DefNameCache& names, bool special)
      : _output(output), _names(names), _special(special)
  {
  }

  void append(const DesignRouteShape& shape, const DesignRouteShapeAttributes* attributes)
  {
    const auto step = _path.advance(shape, attributes);
    if (!step.previous) {
      writeShapePathHeader(_output, _names, shape, attributes, _first, _special);
      _first = false;
      // An edit may detach the first shape from its preceding jump.
      // A new path always begins with an ordinary coordinate.
      _output.writeRoutingPoint(step.start.position, nullptr, step.start.flags & ~DesignWirePointFlag::kVirtual, step.start.extension);
      writeShapePathFirstPointOptions(_output, shape, attributes, _special);
    } else if (std::holds_alternative<DesignRoutePoint>(shape.geometry) && (step.start.flags & DesignWirePointFlag::kVirtual)) {
      _output.writeRoutingPoint(step.start.position, &step.previous->position, step.start.flags, step.start.extension);
    }
    if (const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry)) {
      writeMask(shape, attributes);
      const auto& end = segment->end;
      _output.writeRoutingPoint(end.position, &step.start.position, end.flags, end.extension);
    } else if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry)) {
      writeShapeVia(_output, _names, via->via);
    } else if (const auto* patch = std::get_if<DesignRoutePatch>(&shape.geometry)) {
      writeMask(shape, attributes);
      _output.writeRoutingRectangle(relativeRouteRectangle(patch->rectangle, patch->anchor.position));
    }
  }

 private:
  void writeMask(const DesignRouteShape& shape, const DesignRouteShapeAttributes* attributes)
  {
    if ((shape.flags & DesignWirePathFlag::kHasMask) != 0u) {
      if (attributes == nullptr) {
        throw std::logic_error("route Shape has MASK flag but no attributes during DEF export");
      }
      _output << " MASK " << attributes->mask;
    }
  }

  DefTextOutput& _output;
  const DefNameCache& _names;
  bool _special;
  bool _first = true;
  DefPathState _path;
};

void writeNetSection(DefTextOutput& output, const DesignStore& design, const DefNameCache& names,
                     const std::vector<DesignNetId>& nets, std::string_view section)
{
  if (nets.empty()) {
    return;
  }
  const auto& netlist = design.netlistStorage();
  const auto& routing = design.routingStorage();
  const auto& library = design.libraryRegistry().registry();
  const bool special = section == "SPECIALNETS";
  output << section << ' ' << nets.size() << " ;\n";
  for (const auto id : nets) {
    const auto& net = netlist.net(id);
    const auto instance_pins = netlist.instanceTerms(id);
    const auto io_pins = netlist.blockTerms(id);
    const bool must_join = (net.flags & DesignNetFlag::kMustJoin) != 0u;
    std::size_t first_instance_pin = 0;
    if (must_join) {
      if (special || instance_pins.size() != 1u || !io_pins.empty()) {
        throw std::logic_error("DEF MUSTJOIN requires exactly one component pin and no top-level IO pins");
      }
      const auto& pin = netlist.instanceTerm(instance_pins.front());
      const auto& instance = netlist.instance(pin.instance);
      const auto& term = library.get<const LibraryMasterTerm>(pin.master_term.entity());
      output << "- MUSTJOIN ( " << instance.name << ' ' << term.name << " )";
      first_instance_pin = instance_pins.size();
    } else {
      output << "- " << net.name;
    }
    if (const auto* wildcard = netlist.specialNetWildcard(id)) {
      for (const auto& selector : wildcard->selectors) {
        output << "\n  ( * " << selector.term_name << " )";
      }
    }
    // Placement GR consumes regular net endpoints in DEF order. Keep the
    // port-first convention without changing storage or special net order.
    const auto write_ports = [&] {
      for (const auto pin_id : io_pins) {
        output << "\n  ( PIN " << netlist.blockTerm(pin_id).name << " )";
      }
    };
    if (!special) {
      write_ports();
    }
    for (std::size_t index = first_instance_pin; index < instance_pins.size(); ++index) {
      const auto pin_id = instance_pins[index];
      const auto& pin = netlist.instanceTerm(pin_id);
      const auto& instance = netlist.instance(pin.instance);
      const auto& term = library.get<const LibraryMasterTerm>(pin.master_term.entity());
      output << "\n  ( " << instance.name << ' ' << term.name << " )";
    }
    if (special) {
      write_ports();
    }
    if (const auto use = signalUseName(net.use); !use.empty()) {
      output << "\n  + USE " << use;
    }
    if (const auto source = netSourceName(net.source); !source.empty()) {
      output << "\n  + SOURCE " << source;
    }
    if ((net.flags & DesignNetFlag::kHasWeight) != 0u) {
      output << "\n  + WEIGHT " << net.weight;
    }
    if ((net.flags & DesignNetFlag::kFixedBump) != 0u) {
      output << "\n  + FIXEDBUMP";
    }
    if ((net.flags & DesignNetFlag::kHasNonDefaultRule) != 0u) {
      output << "\n  + NONDEFAULTRULE " << nonDefaultRuleName(design, net);
    }
    if (const auto* options = netlist.netOptions(id); options != nullptr) {
      writeNetOptions(output, names, *options);
    }
    writeNetGeometry(output, names, routing.netShapes(id));
    for (const auto wire_id : routing.wireIds(id)) {
      const auto& wire = routing.wire(wire_id);
      output << "\n  + " << wireStatusName(wire.status);
      if (const auto shield = routing.shieldNet(wire); !shield.empty()) output << ' ' << shield;
      ShapePathWriter path_writer{output, names, special};
      routing.forEachShape(wire_id, [&](DesignRouteShapeId, const DesignRouteShape& shape,
                                        const DesignRouteShapeAttributes* attributes) {
        path_writer.append(shape, attributes);
      });
    }
    writeObjectProperties(output, design, id.entity());
    output << "\n  ;\n";
  }
  output << "END " << section << "\n\n";
}
}  // namespace

void writeViasAndNonDefaultRules(DefTextOutput& output, const DesignStore& design, const DefNameCache& names)
{
  const auto& routing = design.routingStorage();
  const auto vias = routing.vias();
  if (!vias.empty()) {
    output << "VIAS " << vias.size() << " ;\n";
    for (const auto id : vias) {
      const auto& via = routing.via(id);
      output << "- " << via.name;
      if ((via.flags & DesignViaFlag::kHasPatternName) != 0u) {
        output << "\n  + PATTERNNAME " << via.pattern_name;
      }
      if ((via.flags & DesignViaFlag::kGenerated) != 0u) {
        const auto& formula = via.generated;
        const auto& rule = design.techRegistry().registry().get<const TechViaRuleGenerate>(formula.via_rule.entity());
        output << "\n  + VIARULE " << rule.name;
        output << "\n  + CUTSIZE " << formula.cut_size_x << ' ' << formula.cut_size_y;
        output << "\n  + LAYERS " << names.layerName(formula.bottom_layer) << ' '
               << names.layerInfo(TechLayerId{formula.cut_layer.entity()}).name << ' ' << names.layerName(formula.top_layer);
        output << "\n  + CUTSPACING " << formula.cut_spacing_x << ' ' << formula.cut_spacing_y;
        output << "\n  + ENCLOSURE " << formula.bottom_enclosure_x << ' ' << formula.bottom_enclosure_y << ' ' << formula.top_enclosure_x
               << ' ' << formula.top_enclosure_y;
        if ((formula.flags & DesignGeneratedViaFlag::kHasRowCol) != 0u) {
          output << "\n  + ROWCOL " << formula.row_count << ' ' << formula.column_count;
        }
        if ((formula.flags & DesignGeneratedViaFlag::kHasCutPattern) != 0u) {
          output << "\n  + PATTERN " << formula.cut_pattern;
        }
        if ((formula.flags & DesignGeneratedViaFlag::kHasOrigin) != 0u) {
          output << "\n  + ORIGIN " << formula.origin.x << ' ' << formula.origin.y;
        }
        if ((formula.flags & DesignGeneratedViaFlag::kHasOffset) != 0u) {
          output << "\n  + OFFSET " << formula.bottom_offset.x << ' ' << formula.bottom_offset.y << ' ' << formula.top_offset.x << ' '
                 << formula.top_offset.y;
        }
      } else {
        for (const auto& rectangle : via.rectangles) {
          output << "\n  + RECT " << names.layerInfo(rectangle.layer).name;
          if (rectangle.mask != 0u) {
            output << " + MASK " << rectangle.mask;
          }
          output << " ( " << rectangle.rectangle.ll_x << ' ' << rectangle.rectangle.ll_y << " ) ( " << rectangle.rectangle.ur_x << ' '
                 << rectangle.rectangle.ur_y << " )";
        }
        for (const auto& polygon : via.polygons) {
          output << "\n  + POLYGON " << names.layerInfo(polygon.layer).name;
          if (polygon.mask != 0u) {
            output << " + MASK " << polygon.mask;
          }
          writePolygon(output, polygon.points);
        }
      }
      output << "\n  ;\n";
    }
    output << "END VIAS\n\n";
  }

  const auto non_default_rules = routing.nonDefaultRules();
  if (!non_default_rules.empty()) {
    output << "NONDEFAULTRULES " << non_default_rules.size() << " ;\n";
    for (const auto id : non_default_rules) {
      const auto& rule = routing.nonDefaultRule(id);
      output << "- " << rule.name;
      if ((rule.flags & DesignNonDefaultRuleFlag::kHardSpacing) != 0u) {
        output << "\n  + HARDSPACING";
      }
      for (const auto& layer_rule : rule.layer_rules) {
        output << "\n  + LAYER " << names.layerInfo(layer_rule.layer).name << " WIDTH " << layer_rule.width;
        if ((layer_rule.flags & DesignNdrLayerRuleFlag::kHasDiagWidth) != 0u) {
          output << " DIAGWIDTH " << layer_rule.diag_width;
        }
        if ((layer_rule.flags & DesignNdrLayerRuleFlag::kHasSpacing) != 0u) {
          output << " SPACING " << layer_rule.spacing;
        }
        if ((layer_rule.flags & DesignNdrLayerRuleFlag::kHasWireExtension) != 0u) {
          output << " WIREEXT " << layer_rule.wire_extension;
        }
      }
      for (const auto& via : rule.vias) {
        output << "\n  + VIA " << viaName(names, via);
      }
      for (const auto via_rule : rule.via_rules) {
        output << "\n  + VIARULE " << design.techRegistry().registry().get<const TechViaRuleGenerate>(via_rule.entity()).name;
      }
      for (const auto& min_cuts : rule.min_cuts) {
        output << "\n  + MINCUTS " << names.layerInfo(TechLayerId{min_cuts.layer.entity()}).name << ' ' << min_cuts.cut_count;
      }
      writeProperties(output, rule.properties);
      output << "\n  ;\n";
    }
    output << "END NONDEFAULTRULES\n\n";
  }

}

void writeNets(DefTextOutput& output, const DesignStore& design, const DefNameCache& names)
{
  const auto& netlist = design.netlistStorage();
  auto special_nets = netlist.specialNets();
  // Emit overlapping wildcard declarations in their original order.
  const auto wildcard_order = [&](DesignNetId net) {
    const auto* wildcard = netlist.specialNetWildcard(net);
    return wildcard == nullptr ? UINT64_MAX : wildcard->selectors.front().order;
  };
  std::stable_sort(special_nets.begin(), special_nets.end(),
                   [&](auto lhs, auto rhs) { return wildcard_order(lhs) < wildcard_order(rhs); });
  writeNetSection(output, design, names, special_nets, "SPECIALNETS");
  // Match COMPONENTS and PINS without changing wildcard precedence.
  auto regular_nets = netlist.regularNets();
  std::ranges::reverse(regular_nets);
  writeNetSection(output, design, names, regular_nets, "NETS");
}

}  // namespace eccdb::def_detail

// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "def/detail/DefImportContext.h"
#include "defiNet.hpp"
#include "defiNonDefault.hpp"
#include "defiPath.hpp"
#include "defiVia.hpp"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/non_default_rule/component/NonDefaultRuleComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/component/WireRouting.h"
#include "design/via/component/ViaComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "tech/cut_layer/model/CutLayerComponents.h"

namespace eccdb::def_detail {

using namespace LefDefParser;

namespace {

bool isPinConnection(std::string_view value)
{
  return value.size() == 3u && std::toupper(static_cast<unsigned char>(value[0])) == 'P'
         && std::toupper(static_cast<unsigned char>(value[1])) == 'I' && std::toupper(static_cast<unsigned char>(value[2])) == 'N';
}

uint32_t exactSizeUint32(std::size_t value, const char* field)
{
  if (value > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error(std::string(field) + " exceeds uint32_t");
  }
  return static_cast<uint32_t>(value);
}

DesignNetPattern netPattern(const char* value)
{
  const auto name = upper(requiredText(value, "NET PATTERN"));
  if (name == "BALANCED") {
    return DesignNetPattern::kBalanced;
  }
  if (name == "STEINER") {
    return DesignNetPattern::kSteiner;
  }
  if (name == "TRUNK") {
    return DesignNetPattern::kTrunk;
  }
  if (name == "WIREDLOGIC") {
    return DesignNetPattern::kWiredLogic;
  }
  throw std::runtime_error("unsupported NET PATTERN: " + name);
}

DesignWireStatus wireStatus(const char* value)
{
  const auto name = upper(requiredText(value, "wire status"));
  if (name == "ROUTED") {
    return DesignWireStatus::kRouted;
  }
  if (name == "FIXED") {
    return DesignWireStatus::kFixed;
  }
  if (name == "COVER") {
    return DesignWireStatus::kCover;
  }
  if (name == "SHIELD") {
    return DesignWireStatus::kShield;
  }
  if (name == "NOSHIELD") {
    return DesignWireStatus::kNoShield;
  }
  throw std::runtime_error("unsupported wire status: " + name);
}

void resolveWireVia(DirectContext& context, DesignWireVia& via, std::string_view name)
{
  const auto local_via = context.design.routingStorage().findVia(name);
  const auto tech_via = context.tech_vias.find(std::string{name});
  if (static_cast<bool>(local_via) == (tech_via != context.tech_vias.end())) {
    throw std::runtime_error("wire VIA name must resolve to exactly one VIA: " + std::string{name});
  }
  if (local_via) {
    via.design_via = local_via;
  } else {
    via.tech_via = tech_via->second;
  }
}

struct ParsedPathElement
{
  std::variant<DesignWirePoint, DesignWireVia, Rect> geometry;
  uint32_t mask;
};

struct ParsedPath
{
  TechRoutingLayerId layer;
  uint32_t flags = 0;
  DesignRouteShapeAttributes attributes;
  std::vector<ParsedPathElement> elements;
};

ParsedPath parsePath(DirectContext& context, const defiPath& source)
{
  ParsedPath path;
  uint32_t pending_mask = 0;
  const auto append = [&](auto geometry) { path.elements.push_back({std::move(geometry), std::exchange(pending_mask, 0u)}); };
  std::optional<std::array<uint32_t, 3>> pending_via_mask;
  source.initTraverse();
  while (const auto token = source.next()) {
    switch (token) {
      case DEFIPATH_LAYER:
        if (path.layer) {
          throw std::runtime_error("one SI2 path contains multiple layers; expected NEW to create a new path");
        }
        path.layer = directRoutingLayer(context, requiredText(source.getLayer(), "wire path layer"), "NET wire");
        break;
      case DEFIPATH_WIDTH:
        path.flags |= DesignWirePathFlag::kHasWidth;
        path.attributes.width = source.getWidth();
        break;
      case DEFIPATH_MASK:
        pending_mask = static_cast<uint32_t>(source.getMask());
        break;
      case DEFIPATH_TAPER:
        path.flags |= DesignWirePathFlag::kTaper;
        break;
      case DEFIPATH_TAPERRULE:
        path.flags |= DesignWirePathFlag::kHasTaperRule;
        path.attributes.taper_rule = requiredText(source.getTaperRule(), "wire TAPERRULE");
        break;
      case DEFIPATH_SHAPE:
        path.flags |= DesignWirePathFlag::kHasShape;
        path.attributes.shape = requiredText(source.getShape(), "special wire SHAPE");
        break;
      case DEFIPATH_STYLE:
        path.flags |= DesignWirePathFlag::kHasStyle;
        path.attributes.style = source.getStyle();
        break;
      case DEFIPATH_POINT: {
        int x = 0;
        int y = 0;
        source.getPoint(&x, &y);
        append(DesignWirePoint{.position = {x, y}});
        break;
      }
      case DEFIPATH_FLUSHPOINT: {
        int x = 0;
        int y = 0;
        int extension = 0;
        source.getFlushPoint(&x, &y, &extension);
        append(DesignWirePoint{.position = {x, y}, .flags = DesignWirePointFlag::kHasExtension, .extension = extension});
        break;
      }
      case DEFIPATH_VIRTUALPOINT: {
        int x = 0;
        int y = 0;
        source.getVirtualPoint(&x, &y);
        append(DesignWirePoint{.position = {x, y}, .flags = DesignWirePointFlag::kVirtual});
        break;
      }
      case DEFIPATH_VIAMASK:
        pending_via_mask
            = std::array<uint32_t, 3>{static_cast<uint32_t>(source.getViaTopMask()), static_cast<uint32_t>(source.getViaCutMask()),
                                      static_cast<uint32_t>(source.getViaBottomMask())};
        break;
      case DEFIPATH_VIA: {
        DesignWireVia via;
        resolveWireVia(context, via, requiredText(source.getVia(), "wire VIA"));
        if (pending_via_mask) {
          via.flags |= DesignWireViaFlag::kHasMask;
          via.top_mask = (*pending_via_mask)[0];
          via.cut_mask = (*pending_via_mask)[1];
          via.bottom_mask = (*pending_via_mask)[2];
          pending_via_mask.reset();
        }
        append(via);
        break;
      }
      case DEFIPATH_VIAROTATION:
      case DEFIPATH_VIADATA: {
        auto* via = path.elements.empty() ? nullptr : std::get_if<DesignWireVia>(&path.elements.back().geometry);
        if (via == nullptr) {
          throw std::runtime_error("wire VIA option requires a preceding VIA");
        }
        if (token == DEFIPATH_VIAROTATION) {
          via->orientation = orientation(source.getViaRotationStr());
          break;
        }
        int columns = 0;
        int rows = 0;
        int step_x = 0;
        int step_y = 0;
        source.getViaData(&columns, &rows, &step_x, &step_y);
        via->flags |= DesignWireViaFlag::kHasArray;
        via->columns = static_cast<uint32_t>(columns);
        via->rows = static_cast<uint32_t>(rows);
        via->step_x = step_x;
        via->step_y = step_y;
        break;
      }
      case DEFIPATH_RECT: {
        int ll_x = 0;
        int ll_y = 0;
        int ur_x = 0;
        int ur_y = 0;
        source.getViaRect(&ll_x, &ll_y, &ur_x, &ur_y);
        append(Rect{ll_x, ll_y, ur_x, ur_y}.normalized());
        break;
      }
      default:
        throw std::runtime_error("unsupported SI2 wire path token");
    }
  }
  if (pending_via_mask) {
    throw std::runtime_error("wire VIA MASK is not followed by a VIA");
  }
  if (!path.layer) {
    throw std::runtime_error("wire path requires a layer");
  }

  return path;
}

struct ParsedWire
{
  DesignWire component;
  std::vector<ParsedPath> paths;
};

ParsedWire parseWire(DirectContext& context, const defiWire& source)
{
  ParsedWire target{.component = DesignWire{.status = wireStatus(source.wireType())}};
  if (target.component.status == DesignWireStatus::kShield) {
    target.component.shield_net
        = context.design.designRegistry().symbols().intern(requiredText(source.wireShieldNetName(), "SHIELD net name"));
  }
  target.paths.reserve(static_cast<std::size_t>(source.numPaths()));
  for (int index = 0; index < source.numPaths(); ++index) {
    const auto* path = source.path(index);
    if (path == nullptr) {
      throw std::runtime_error("SI2 returned a null wire path");
    }
    target.paths.push_back(parsePath(context, *path));
  }
  return target;
}

Rect absoluteShapeRectangle(Rect delta, Point anchor)
{
  const auto checked = [](int64_t value) -> int32_t {
    if (value < std::numeric_limits<int32_t>::min() || value > std::numeric_limits<int32_t>::max()) {
      throw std::overflow_error("wire RECT coordinate exceeds int32 range");
    }
    return static_cast<int32_t>(value);
  };
  return Rect{.ll_x = checked(static_cast<int64_t>(delta.ll_x) + anchor.x),
              .ll_y = checked(static_cast<int64_t>(delta.ll_y) + anchor.y),
              .ur_x = checked(static_cast<int64_t>(delta.ur_x) + anchor.x),
              .ur_y = checked(static_cast<int64_t>(delta.ur_y) + anchor.y)}
      .normalized();
}

void appendParsedPathShapes(DirectContext& context, DesignWire& wire, const ParsedPath& path)
{
  if (path.elements.empty() || !std::holds_alternative<DesignWirePoint>(path.elements.front().geometry)) {
    throw std::invalid_argument("design wire path must begin with a point");
  }

  auto& routing = context.design.routingStorage();
  const auto source_path = exactSizeUint32(wire.order.size(), "wire source path");
  TechRoutingLayerId current_layer = path.layer;
  DesignWirePoint anchor = std::get<DesignWirePoint>(path.elements.front().geometry);
  constexpr uint32_t value_flags = DesignWirePathFlag::kHasWidth | DesignWirePathFlag::kHasMask | DesignWirePathFlag::kHasTaperRule
                                   | DesignWirePathFlag::kHasShape | DesignWirePathFlag::kHasStyle;

  const auto append = [&](DesignRouteGeometry geometry, uint32_t mask) {
    const auto flags = path.flags | (mask == 0 ? 0u : DesignWirePathFlag::kHasMask);
    std::optional<DesignRouteShapeAttributes> attributes;
    if ((flags & value_flags) != 0u) {
      attributes = path.attributes;
      attributes->mask = mask;
    }
    routing.appendShape(
        wire, DesignRouteShape{.layer = current_layer, .flags = flags, .source_path = source_path, .geometry = std::move(geometry)},
        std::move(attributes));
  };

  for (std::size_t index = 1; index < path.elements.size(); ++index) {
    const auto& [geometry, mask] = path.elements[index];
    if (const auto* point = std::get_if<DesignWirePoint>(&geometry)) {
      append(DesignRouteSegment{.begin = anchor, .end = *point}, mask);
      anchor = *point;
    } else if (const auto* via = std::get_if<DesignWireVia>(&geometry)) {
      append(DesignRouteVia{.origin = anchor, .via = *via, .exit_layer = {}}, mask);
      current_layer = wire.vias.back().exit_layer;
    } else {
      append(DesignRoutePatch{.anchor = anchor, .rectangle = absoluteShapeRectangle(std::get<Rect>(geometry), anchor.position)}, mask);
    }
  }

  if (path.elements.size() == 1) {
    append(DesignRoutePoint{.point = anchor}, path.elements.front().mask);
  }
}

DesignWireId createParsedWire(DirectContext& context, ParsedWire parsed)
{
  if (parsed.paths.empty()) {
    throw std::invalid_argument("design wire requires at least one path");
  }
  auto& routing = context.design.routingStorage();
  for (const auto& path : parsed.paths)
    appendParsedPathShapes(context, parsed.component, path);
  return routing.createWire(std::move(parsed.component));
}

void directConnectIoPin(DirectContext& context, DesignIoPinId pin_id, DesignNetId net_id, bool special)
{
  auto& netlist = context.design.netlistStorage();
  const auto& pin = netlist.ioPin(pin_id);
  const auto previous = special ? pin.special_net : pin.net;
  if (previous == net_id) {
    return;
  }
  if (previous) {
    directDiagnostic(context, "DUPLICATE NET CONNECTION");
  }
  netlist.connect(pin_id, net_id);
}

void directConnectInstancePin(DirectContext& context, DesignInstancePinId pin_id, DesignNetId net_id, bool special)
{
  auto& netlist = context.design.netlistStorage();
  const auto& pin = netlist.instancePin(pin_id);
  const auto previous = special ? pin.special_net : pin.net;
  if (previous == net_id) {
    return;
  }
  if (previous) {
    directDiagnostic(context, "DUPLICATE NET CONNECTION");
  }
  netlist.connect(pin_id, net_id);
}

void directConnect(DirectContext& context, DesignNetId net_id, bool special, std::string instance, std::string pin)
{
  auto& netlist = context.design.netlistStorage();
  if (isPinConnection(instance)) {
    const auto pin_name = instance == "PIN" ? pin : instance;
    const auto pin_id = netlist.findIoPin(pin_name);
    if (!pin_id) {
      context.pending_connections.push_back({.net = net_id, .special = special, .instance = std::move(instance), .pin = std::move(pin)});
      return;
    }
    directConnectIoPin(context, pin_id, net_id, special);
    return;
  }
  if (instance == "*") {
    if (!special) {
      throw std::runtime_error("wildcard COMPONENT connection is only valid for SPECIALNETS");
    }
    netlist.addSpecialNetWildcard(net_id, pin);
    return;
  }
  const auto instance_id = netlist.findInstance(instance);
  if (!instance_id) {
    context.pending_connections.push_back({.net = net_id, .special = special, .instance = std::move(instance), .pin = std::move(pin)});
    return;
  }
  const auto pin_id = netlist.findInstancePin(instance_id, pin);
  if (!pin_id) {
    throw std::runtime_error("NET references an unknown instance pin: " + instance + "/" + pin);
  }
  directConnectInstancePin(context, pin_id, net_id, special);
}

}  // namespace

void directResolvePending(DirectContext& context)
{
  auto& netlist = context.design.netlistStorage();
  for (const auto& pending : context.pending_regions) {
    const auto region = context.design.constraintStorage().findRegion(pending.name);
    if (!region) {
      throw std::runtime_error("COMPONENT references an unknown REGION: " + pending.name);
    }
    auto instance = netlist.instance(pending.instance);
    instance.flags |= DesignInstanceFlag::kHasRegion;
    instance.region = region;
    netlist.updateInstance(pending.instance, std::move(instance));
  }
  for (const auto& pending : context.pending_group_regions) {
    const auto region = context.design.constraintStorage().findRegion(pending.name);
    if (!region) {
      throw std::runtime_error("GROUP references an unknown REGION: " + pending.name);
    }
    auto group = context.design.constraintStorage().group(pending.group);
    group.flags |= DesignGroupFlag::kHasRegion;
    group.region = region;
    context.design.constraintStorage().updateGroup(pending.group, std::move(group));
  }
  for (const auto& pending : context.pending_pin_nets) {
    const auto regular = netlist.findRegularNet(pending.net);
    const auto special = netlist.findSpecialNet(pending.net);
    if (!regular && !special) {
      throw std::runtime_error("PIN references an unknown NET: " + pending.net);
    }
    const bool use_special = (netlist.ioPin(pending.pin).flags & DesignIoPinFlag::kSpecial) != 0u && special;
    directConnectIoPin(context, pending.pin, use_special ? special : (regular ? regular : special), use_special || !regular);
  }
  for (const auto& pending : context.pending_connections) {
    if (!pending.instance.empty() && pending.instance != "*" && !isPinConnection(pending.instance)
        && !netlist.findInstance(pending.instance)) {
      throw std::runtime_error("NET references an unknown COMPONENT: " + pending.instance);
    }
    if (isPinConnection(pending.instance) && !netlist.findIoPin(pending.pin)) {
      // OpenDB materializes an undeclared top-level PIN referenced by NETS.
      // Keep the same permissive behavior so normalized DEF can be imported
      // back without inventing geometry or placement data.
      DesignIoPin synthetic_pin{.name = pending.pin, .direction = DesignIoPinDirection::kInput, .use = DesignSignalUse::kSignal};
      if (pending.special)
        synthetic_pin.flags |= DesignIoPinFlag::kSpecial;
      const auto synthetic_id = netlist.createIoPin(std::move(synthetic_pin));
      directConnectIoPin(context, synthetic_id, pending.net, pending.special);
      continue;
    }
    directConnect(context, pending.net, pending.special, pending.instance, pending.pin);
  }
  context.pending_regions.clear();
  context.pending_group_regions.clear();
  context.pending_pin_nets.clear();
  context.pending_connections.clear();
}

int directViaCallback(defrCallbackType_e type, defiVia* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrViaCbkType || source == nullptr)
      throw std::runtime_error("invalid SI2 VIA callback");
    DesignViaInput target{.name = requiredText(source->name(), "VIA name")};
    if (context.design.routingStorage().findVia(target.name))
      throw std::runtime_error("duplicate DEF VIA: " + target.name);
    std::string via_rule_name;
    std::string bottom_layer;
    std::string cut_layer;
    std::string top_layer;
    if (source->hasViaRule()) {
      target.flags |= DesignViaFlag::kGenerated;
      char* via_rule = nullptr;
      char* bottom = nullptr;
      char* cut = nullptr;
      char* top = nullptr;
      source->viaRule(&via_rule, &target.generated.cut_size_x, &target.generated.cut_size_y, &bottom, &cut, &top,
                      &target.generated.cut_spacing_x, &target.generated.cut_spacing_y, &target.generated.bottom_enclosure_x,
                      &target.generated.bottom_enclosure_y, &target.generated.top_enclosure_x, &target.generated.top_enclosure_y);
      via_rule_name = requiredText(via_rule, "generated VIA VIARULE");
      bottom_layer = requiredText(bottom, "generated VIA bottom layer");
      cut_layer = requiredText(cut, "generated VIA cut layer");
      top_layer = requiredText(top, "generated VIA top layer");
      if (source->hasRowCol()) {
        int rows = 0;
        int columns = 0;
        source->rowCol(&rows, &columns);
        target.generated.flags |= DesignGeneratedViaFlag::kHasRowCol;
        target.generated.row_count = exactUint32(rows, "generated VIA ROWCOL rows");
        target.generated.column_count = exactUint32(columns, "generated VIA ROWCOL columns");
      }
      if (source->hasOrigin()) {
        target.generated.flags |= DesignGeneratedViaFlag::kHasOrigin;
        source->origin(&target.generated.origin.x, &target.generated.origin.y);
      }
      if (source->hasOffset()) {
        target.generated.flags |= DesignGeneratedViaFlag::kHasOffset;
        source->offset(&target.generated.bottom_offset.x, &target.generated.bottom_offset.y, &target.generated.top_offset.x,
                       &target.generated.top_offset.y);
      }
      if (source->hasCutPattern()) {
        target.generated.flags |= DesignGeneratedViaFlag::kHasCutPattern;
        target.generated.cut_pattern = requiredText(source->cutPattern(), "generated VIA PATTERN");
      }
    }
    target.rectangles.reserve(static_cast<std::size_t>(source->numLayers()));
    for (int index = 0; index < source->numLayers(); ++index) {
      char* layer = nullptr;
      int ll_x = 0;
      int ll_y = 0;
      int ur_x = 0;
      int ur_y = 0;
      source->layer(index, &layer, &ll_x, &ll_y, &ur_x, &ur_y);
      DesignViaRectangle rectangle{.layer = requiredMapped(context.layers, requiredText(layer, "VIA RECT layer")),
                                   .rectangle = Rect{ll_x, ll_y, ur_x, ur_y}.normalized()};
      if (source->hasRectMask(index))
        rectangle.mask = static_cast<uint32_t>(source->rectMask(index));
      target.rectangles.push_back(std::move(rectangle));
    }
    target.polygons.reserve(static_cast<std::size_t>(source->numPolygons()));
    for (int index = 0; index < source->numPolygons(); ++index) {
      DesignViaPolygon polygon{.layer = requiredMapped(context.layers, requiredText(source->polygonName(index), "VIA POLYGON layer")),
                               .points = points(source->getPolygon(index), "VIA POLYGON")};
      if (source->hasPolyMask(index))
        polygon.mask = static_cast<uint32_t>(source->polyMask(index));
      target.polygons.push_back(std::move(polygon));
    }
    if (source->hasPattern()) {
      target.flags |= DesignViaFlag::kHasPatternName;
      target.pattern_name = requiredText(source->pattern(), "VIA PATTERNNAME");
    }
    if ((target.flags & DesignViaFlag::kGenerated) != 0u) {
      target.generated.via_rule = requiredMapped(context.via_rules, via_rule_name);
      target.generated.bottom_layer = TechRoutingLayerId{requiredMapped(context.layers, bottom_layer).entity()};
      target.generated.cut_layer = TechCutLayerId{requiredMapped(context.layers, cut_layer).entity()};
      target.generated.top_layer = TechRoutingLayerId{requiredMapped(context.layers, top_layer).entity()};
    }
    static_cast<void>(context.design.routingStorage().createVia(std::move(target)));
  });
}

int directNdrCallback(defrCallbackType_e type, defiNonDefault* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrNonDefaultCbkType || source == nullptr)
      throw std::runtime_error("invalid SI2 NONDEFAULTRULE callback");
    DesignNonDefaultRule target{.name = requiredText(source->name(), "NONDEFAULTRULE name")};
    if (context.design.routingStorage().findNonDefaultRule(target.name))
      throw std::runtime_error("duplicate DEF NONDEFAULTRULE: " + target.name);
    if (source->hasHardspacing())
      target.flags |= DesignNonDefaultRuleFlag::kHardSpacing;
    target.layer_rules.reserve(static_cast<std::size_t>(source->numLayers()));
    for (int index = 0; index < source->numLayers(); ++index) {
      DesignNdrLayerRule rule{.layer = requiredMapped(context.layers, requiredText(source->layerName(index), "NONDEFAULTRULE LAYER")),
                              .width = source->layerWidthVal(index)};
      if (source->hasLayerDiagWidth(index)) {
        rule.flags |= DesignNdrLayerRuleFlag::kHasDiagWidth;
        rule.diag_width = source->layerDiagWidthVal(index);
      }
      if (source->hasLayerSpacing(index)) {
        rule.flags |= DesignNdrLayerRuleFlag::kHasSpacing;
        rule.spacing = source->layerSpacingVal(index);
      }
      if (source->hasLayerWireExt(index)) {
        rule.flags |= DesignNdrLayerRuleFlag::kHasWireExtension;
        rule.wire_extension = source->layerWireExtVal(index);
      }
      target.layer_rules.push_back(std::move(rule));
    }
    target.vias.reserve(static_cast<std::size_t>(source->numVias()));
    for (int index = 0; index < source->numVias(); ++index) {
      const auto name = requiredText(source->viaName(index), "NONDEFAULTRULE VIA");
      const auto tech = context.tech_vias.find(name);
      const auto design = context.design.routingStorage().findVia(name);
      if ((tech != context.tech_vias.end()) == static_cast<bool>(design))
        throw std::runtime_error("NONDEFAULTRULE VIA must resolve to exactly one VIA: " + name);
      target.vias.push_back(tech != context.tech_vias.end() ? DesignNdrViaRef{.tech_via = tech->second}
                                                            : DesignNdrViaRef{.design_via = design});
    }
    target.via_rules.reserve(static_cast<std::size_t>(source->numViaRules()));
    for (int index = 0; index < source->numViaRules(); ++index) {
      target.via_rules.push_back(requiredMapped(context.via_rules, requiredText(source->viaRuleName(index), "NONDEFAULTRULE VIARULE")));
    }
    target.min_cuts.reserve(static_cast<std::size_t>(source->numMinCuts()));
    for (int index = 0; index < source->numMinCuts(); ++index) {
      target.min_cuts.push_back(DesignNdrMinCutsRule{
          .layer = TechCutLayerId{requiredMapped(context.layers, requiredText(source->cutLayerName(index), "NONDEFAULTRULE MINCUTS layer"))
                                      .entity()},
          .cut_count = exactUint32(source->numCuts(index), "MINCUTS count")});
    }
    target.properties = readProperties(*source);
    static_cast<void>(context.design.routingStorage().createNonDefaultRule(std::move(target)));
  });
}

int directNetCallback(defrCallbackType_e type, defiNet* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if ((type != defrNetCbkType && type != defrSNetCbkType) || source == nullptr) {
      throw std::runtime_error("invalid SI2 NET callback");
    }
    const bool special = type == defrSNetCbkType;
    const bool must_join = source->numConnections() > 0 && source->pinIsMustJoin(0);
    DesignNet target;
    std::string net_name;
    if (must_join) {
      if (special || source->numConnections() != 1 || isPinConnection(requiredText(source->instance(0), "MUSTJOIN instance"))) {
        throw std::runtime_error("DEF MUSTJOIN requires exactly one regular-net component pin reference");
      }
      target.flags |= DesignNetFlag::kMustJoin;
      do {
        net_name = "__idb_mustjoin_" + std::to_string(context.must_join_index++);
      } while (context.design.netlistStorage().findRegularNet(net_name));
    } else {
      net_name = requiredText(source->name(), "NET name");
      const auto& netlist = context.design.netlistStorage();
      if (special ? netlist.findSpecialNet(net_name) : netlist.findRegularNet(net_name))
        throw std::runtime_error("duplicate DEF NET/SPECIALNET: " + net_name);
    }
    target.name = net_name;
    if (source->hasUse())
      target.use = signalUse(source->use());
    if (source->hasWeight()) {
      target.flags |= DesignNetFlag::kHasWeight;
      target.weight = source->weight();
    }
    if (source->hasFixedbump())
      target.flags |= DesignNetFlag::kFixedBump;
    std::string ndr_name;
    if (source->hasNonDefaultRule()) {
      target.flags |= DesignNetFlag::kHasNonDefaultRule;
      ndr_name = requiredText(source->nonDefaultRule(), "NET NONDEFAULTRULE");
    }
    if (!ndr_name.empty()) {
      const auto local_ndr = context.design.routingStorage().findNonDefaultRule(ndr_name);
      const auto tech_ndr = context.tech_ndrs.find(ndr_name);
      if (local_ndr)
        target.design_non_default_rule = local_ndr;
      else if (tech_ndr != context.tech_ndrs.end())
        target.non_default_rule = tech_ndr->second;
      else
        throw std::runtime_error("NET references an unknown NONDEFAULTRULE: " + ndr_name);
    }
    auto& netlist = context.design.netlistStorage();
    const auto net_id = special ? netlist.createSpecialNet(std::move(target)) : netlist.createNet(std::move(target));
    // Do not attach PINS-declared members before NETS connections. iDB only
    // calls add_io_pin from NETS, so get_driving_pin() walks NETS order.
    // Leftover PINS + NET names are still resolved in directResolvePending.
    for (int index = 0; index < source->numConnections(); ++index) {
      if (source->pinIsMustJoin(index) != (must_join && index == 0))
        throw std::runtime_error("invalid DEF MUSTJOIN connection layout");
      directConnect(context, net_id, special, requiredText(source->instance(index), "NET connection instance"),
                    requiredText(source->pin(index), "NET connection pin"));
      directDiagnostic(context, "NET SYNTHESIZED", static_cast<std::size_t>(source->pinIsSynthesized(index)));
    }
    DesignNetOptions options;
    if (source->hasOriginal()) {
      options.flags |= DesignNetOptionsFlag::kHasOriginal;
      options.original = requiredText(source->original(), "NET ORIGINAL");
    }
    if (source->hasPattern()) {
      options.flags |= DesignNetOptionsFlag::kHasPattern;
      options.pattern = netPattern(source->pattern());
    }
    if (source->hasCap()) {
      options.flags |= DesignNetOptionsFlag::kHasEstimatedCapacitance;
      options.estimated_capacitance = source->cap();
    }
    if (source->hasFrequency()) {
      options.flags |= DesignNetOptionsFlag::kHasFrequency;
      options.frequency = source->frequency();
    }
    if (source->hasXTalk()) {
      options.flags |= DesignNetOptionsFlag::kHasXTalk;
      options.xtalk = source->XTalk();
    }
    if (source->hasStyle()) {
      options.flags |= DesignNetOptionsFlag::kHasStyle;
      options.style = source->style();
    }
    if (source->hasVoltage()) {
      options.flags |= DesignNetOptionsFlag::kHasVoltage;
      options.voltage = exactInt32(source->voltage(), "SPECIALNET VOLTAGE");
    }
    for (int index = 0; index < source->numSpacingRules(); ++index) {
      char* layer = nullptr;
      double spacing = 0.0;
      double range_left = 0.0;
      double range_right = 0.0;
      source->spacingRule(index, &layer, &spacing, &range_left, &range_right);
      DesignNetSpacingRule rule{.spacing = exactInt32(spacing, "SPECIALNET SPACING")};
      if (range_left != spacing || range_right != spacing) {
        rule.flags |= DesignNetSpacingRuleFlag::kHasRange;
        rule.range_left = exactInt32(range_left, "SPECIALNET SPACING RANGE left");
        rule.range_right = exactInt32(range_right, "SPECIALNET SPACING RANGE right");
      }
      rule.layer = directRoutingLayer(context, requiredText(layer, "SPECIALNET SPACING layer"), "SPECIALNET SPACING");
      options.spacing_rules.push_back(std::move(rule));
    }
    if (options.flags != 0u || !options.spacing_rules.empty())
      netlist.setNetOptions(net_id, std::move(options));
    auto& geometry_storage = context.design.geometryStorage();
    for (int index = 0; index < source->numRectangles(); ++index) {
      DesignNetRectangle rectangle{
          .rectangle = Rect{source->xl(index), source->yl(index), source->xh(index), source->yh(index)}.normalized(),
          .route_status = wireStatus(source->rectRouteStatus(index))};
      if (source->rectMask(index) != 0) {
        rectangle.flags |= DesignNetGeometryFlag::kHasMask;
        rectangle.mask = static_cast<uint32_t>(source->rectMask(index));
      }
      if (const auto* shape = source->rectShapeType(index); shape != nullptr && *shape != '\0') {
        rectangle.flags |= DesignNetGeometryFlag::kHasShape;
        rectangle.shape = shape;
      }
      if (rectangle.route_status == DesignWireStatus::kShield)
        rectangle.shield_net = requiredText(source->rectRouteStatusShieldName(index), "SPECIALNET RECT SHIELD net");
      rectangle.layer = directRoutingLayer(context, requiredText(source->rectName(index), "SPECIALNET RECT layer"), "NET RECT");
      static_cast<void>(geometry_storage.appendNetShape(net_id, std::move(rectangle)));
    }
    for (int index = 0; index < source->numPolygons(); ++index) {
      DesignNetPolygon polygon{.points = points(source->getPolygon(index), "SPECIALNET POLYGON"),
                               .route_status = wireStatus(source->polyRouteStatus(index))};
      if (source->polyMask(index) != 0) {
        polygon.flags |= DesignNetGeometryFlag::kHasMask;
        polygon.mask = static_cast<uint32_t>(source->polyMask(index));
      }
      if (const auto* shape = source->polyShapeType(index); shape != nullptr && *shape != '\0') {
        polygon.flags |= DesignNetGeometryFlag::kHasShape;
        polygon.shape = shape;
      }
      if (polygon.route_status == DesignWireStatus::kShield)
        polygon.shield_net = requiredText(source->polyRouteStatusShieldName(index), "SPECIALNET POLYGON SHIELD net");
      polygon.layer = directRoutingLayer(context, requiredText(source->polygonName(index), "SPECIALNET POLYGON layer"), "NET POLYGON");
      static_cast<void>(geometry_storage.appendNetShape(net_id, std::move(polygon)));
    }
    for (int index = 0; index < source->numViaSpecs(); ++index) {
      DesignNetVia via{.origins = points(source->getViaPts(index), "SPECIALNET VIA", 1),
                       .orientation = orientation(source->viaOrientStr(index)),
                       .route_status = wireStatus(source->viaRouteStatus(index))};
      via.top_mask = static_cast<uint32_t>(source->topMaskNum(index));
      via.cut_mask = static_cast<uint32_t>(source->cutMaskNum(index));
      via.bottom_mask = static_cast<uint32_t>(source->bottomMaskNum(index));
      if (via.top_mask != 0u || via.cut_mask != 0u || via.bottom_mask != 0u)
        via.flags |= DesignNetGeometryFlag::kHasMask;
      if (const auto* shape = source->viaShapeType(index); shape != nullptr && *shape != '\0') {
        via.flags |= DesignNetGeometryFlag::kHasShape;
        via.shape = shape;
      }
      if (via.route_status == DesignWireStatus::kShield)
        via.shield_net = requiredText(source->viaRouteStatusShieldName(index), "SPECIALNET VIA SHIELD net");
      const auto via_name = requiredText(source->viaName(index), "SPECIALNET VIA name");
      const auto local_via = context.design.routingStorage().findVia(via_name);
      const auto tech_via = context.tech_vias.find(via_name);
      if (static_cast<bool>(local_via) == (tech_via != context.tech_vias.end()))
        throw std::runtime_error("NET VIA name must resolve to exactly one VIA: " + via_name);
      if (local_via)
        via.design_via = local_via;
      else
        via.tech_via = tech_via->second;
      static_cast<void>(geometry_storage.appendNetShape(net_id, std::move(via)));
    }
    for (int index = 0; index < source->numWires(); ++index) {
      const auto* wire_source = source->wire(index);
      if (wire_source == nullptr)
        throw std::runtime_error("SI2 returned a null NET wire");
      auto wire = parseWire(context, *wire_source);
      wire.component.net = net_id;
      static_cast<void>(createParsedWire(context, std::move(wire)));
    }
    storeProperties(context, net_id.entity(), *source);
    directDiagnostic(context, "NET SUBNET", static_cast<std::size_t>(source->numSubnets()));
    directDiagnostic(context, "NET VPIN", static_cast<std::size_t>(source->numVpins()));
    directDiagnostic(context, "NET obsolete WIDTH", static_cast<std::size_t>(source->numWidthRules()));
    directDiagnostic(context, "NET legacy SHIELD/NOSHIELD",
                     static_cast<std::size_t>(source->numShields() + source->numNoShields() + source->numShieldNets()));
  });
}

}  // namespace eccdb::def_detail

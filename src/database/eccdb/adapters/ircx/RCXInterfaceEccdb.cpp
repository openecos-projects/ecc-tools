// SPDX-License-Identifier: MulanPSL-2.0
#include "RCXInterfaceEccdb.h"

#include <algorithm>
#include <map>
#include <memory>
#include <stdexcept>
#include <utility>

#include "DataManager.hpp"
#include "Database.hpp"
#include "RCXInterface.hpp"
#include "SPEFSanitizer.hpp"
#include "design/DesignStore.h"
#include "adapters/common/PolygonRectDecomposer.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/geometry/RouteViaArray.h"

namespace eccdb::adapters {
namespace {

GTLRectInt rcxRect(Rect rect)
{
  return {rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y};
}

GTLPointInt rcxPoint(Point point)
{
  return {point.x, point.y};
}

bool isSupply(DesignSignalUse use)
{
  return use == DesignSignalUse::kPower || use == DesignSignalUse::kGround;
}

ircx::Direction pinDirection(DesignBlockTermDirection direction)
{
  switch (direction) {
    case DesignBlockTermDirection::kInput: return ircx::Direction::kInput;
    case DesignBlockTermDirection::kOutput: return ircx::Direction::kOutput;
    case DesignBlockTermDirection::kInOut:
    case DesignBlockTermDirection::kFeedThru: return ircx::Direction::kInOut;
    default: return ircx::Direction::kNone;
  }
}

ircx::Direction pinDirection(LibraryMasterTermDirection direction)
{
  switch (direction) {
    case LibraryMasterTermDirection::kInput: return ircx::Direction::kInput;
    case LibraryMasterTermDirection::kOutput:
    case LibraryMasterTermDirection::kOutputTriState: return ircx::Direction::kOutput;
    case LibraryMasterTermDirection::kInOut:
    case LibraryMasterTermDirection::kFeedThru: return ircx::Direction::kInOut;
    default: return ircx::Direction::kNone;
  }
}

class RcxProjection
{
 public:
  RcxProjection(const DatabaseContext& context, ircx::Database& output) : _physical(context), _output(output) {}
  void load();

 private:
  void loadLayers();
  void loadPins(DesignNetId regular, DesignNetId special, ircx::Net& net);
  bool isGrounded(DesignNetId regular, DesignNetId special) const;
  void appendGround(TechLayerId layer, Rect rect, std::vector<ircx::LayerShape>* context = nullptr);
  void loadWires(DesignNetId net_id, ircx::Net& net, bool special);
  void loadDensityGeometry();
  void appendDensity(TechLayerId layer, Rect rect);
  void visitVia(const PhysicalViaPlacement& via, const PhysicalGeometryVisitor& visitor) const;
  void appendVia(TechViaMasterId tech, DesignViaId design, Point origin, DesignOrientation orientation, ircx::Net* net);
  [[nodiscard]] int32_t layerIndex(TechLayerId layer) const
  {
    const auto it = _layer_indices.find(layer.packed());
    return it == _layer_indices.end() ? -1 : it->second;
  }

  PhysicalDesignService _physical;
  ircx::Database& _output;
  std::map<uint64_t, int32_t> _layer_indices;
};

void RcxProjection::loadLayers()
{
  auto& layers = _output.get_layer_table();
  layers.register_design_layer(0, "SUBSTRATE");
  int32_t index = 1;
  _physical.forEachRoutingLayer([&](auto id, auto, auto, const auto& info, const auto& source) {
    _layer_indices.emplace(id.packed(), index);
    layers.register_design_layer(index, info.name);
    layers.set_design_layer_rules(index, {source.width, _physical.routingSpacing(id, source.width)});
    ircx::RoutingLayer layer;
    layer.set_layer_idx(index);
    layer.set_layer_name(info.name);
    layer.set_layer_width(source.width);
    layer.set_is_prefer_horizontal(source.direction == TechRoutingDirection::kHorizontal);
    ircx::TrackInfo tracks;
    _physical.design().floorplanStorage().forEachTrackGrid(id, [&](auto, const auto& grid) {
      if (grid.axis == DesignAxis::kX) {
        tracks.set_x_origin(grid.start);
        tracks.set_x_step(grid.step);
        tracks.set_x_count(grid.track_count);
      } else {
        tracks.set_y_origin(grid.start);
        tracks.set_y_step(grid.step);
        tracks.set_y_count(grid.track_count);
      }
    });
    layer.set_track_info(tracks);
    _output.get_layout_data().get_routing_layer_map().emplace(index++, std::move(layer));
  });
  _physical.forEachCutLayer([&](auto id, auto, const auto& info, const auto& source) {
    _layer_indices.emplace(id.packed(), index);
    int32_t spacing = 0;
    _physical.forEachCutSpacingRule(id, [&](auto, const auto& rule) {
      if (rule.spacing > 0 && (spacing == 0 || rule.spacing < spacing)) {
        spacing = rule.spacing;
      }
    });
    layers.set_design_layer_rules(index, {source.width, spacing});
    layers.register_design_layer(index++, info.name);
  });
}

bool RcxProjection::isGrounded(DesignNetId regular, DesignNetId special) const
{
  const auto& netlist = _physical.design().netlistStorage();
  // A terminal can be attached to just one of two same-name DEF records.
  // Supply classification must match the merged net in either direction.
  if (!regular && special) regular = netlist.findRegularNet(netlist.net(special).name);
  if (regular) {
    const auto& net = netlist.net(regular);
    if (isSupply(net.use)) return true;
    if (!special) special = netlist.findSpecialNet(net.name);
  }
  return special ? isSupply(netlist.net(special).use) : !regular;
}

void RcxProjection::loadPins(DesignNetId regular, DesignNetId special, ircx::Net& net)
{
  auto& pins = net.get_pin_list();
  std::vector<unsigned> priority;
  const auto append_pin = [&](std::string name, ircx::Direction direction, unsigned driver_priority, auto collect) {
    ircx::Pin pin;
    pin.set_pin_name(std::move(name));
    pin.set_direction(direction);
    const auto append_shape = [&](TechLayerId layer, Rect rect) {
      if (const auto index = layerIndex(layer); index > 0) {
        pin.get_layer_shape_list().emplace_back(index, rcxRect(rect));
      }
    };
    const PhysicalGeometryVisitor shapes{
        .rectangle = [&](const auto& shape) { append_shape(shape.layer, shape.rectangle); },
        .polygon = [&](const auto& shape) {
          for (const auto rect : decomposePolygonToRectangles(shape.points)) append_shape(shape.layer, rect);
        }};
    auto pin_geometry = shapes;
    pin_geometry.via = [&](const auto& via) { visitVia(via, shapes); };
    collect(pin_geometry);
    pins.push_back(std::move(pin));
    priority.push_back(driver_priority);
  };
  const auto& netlist = _physical.design().netlistStorage();
  for (const auto net_id : {regular, special}) {
    if (!net_id) continue;
    for (const auto id : netlist.blockTerms(net_id)) {
      const auto& port = netlist.blockTerm(id);
      if (isSupply(port.use) || (net_id == special && regular && port.net == regular)) continue;
      const unsigned rank = port.direction == DesignBlockTermDirection::kInput ? 1
                            : port.direction == DesignBlockTermDirection::kInOut ? 2 : 3;
      append_pin(ircx::escapeSPEFName(port.name), pinDirection(port.direction), rank,
                 [&](const auto& visitor) { _physical.forEachIoPinGeometry(id, visitor); });
    }
    netlist.forEachConnectedInstanceTerm(net_id, [&](auto id) {
      const auto& pin = _physical.instanceTerm(id);
      if (net_id == special && regular && pin.net == regular) return;
      const auto& instance = _physical.instance(pin.instance);
      const auto& term = _physical.masterTerm(pin.master_term);
      const auto direction = pinDirection(term.direction);
      append_pin(ircx::escapeSPEFName(instance.name) + ":" + ircx::escapeSPEFName(term.name), direction,
                 direction == ircx::Direction::kOutput ? 0 : 4, [&](const auto& visitor) {
        if (_physical.isPlaced(pin.instance)) {
          _physical.forEachPlacedInstancePinGeometry(id, visitor);
        }
      });
    });
  }
  if (!priority.empty()) {
    const auto driver = pins.begin() + std::distance(priority.begin(), std::min_element(priority.begin(), priority.end()));
    std::rotate(pins.begin(), driver, driver + 1);
    pins.front().set_is_driver(true);
  }
}

void RcxProjection::appendGround(TechLayerId layer, Rect rect, std::vector<ircx::LayerShape>* context)
{
  const auto index = layerIndex(layer);
  if (index > 0 && rect.ll_x < rect.ur_x && rect.ll_y < rect.ur_y) {
    const auto& shape = _output.get_layout_data().get_env_ground_shapes().emplace_back(index, rcxRect(rect));
    if (context && _physical.layerKind(layer) == GeometryLayerKind::kRouting) {
      context->push_back(shape);
    }
  }
}

void RcxProjection::appendDensity(TechLayerId layer, Rect rect)
{
  if (_physical.layerKind(layer) == GeometryLayerKind::kRouting && rect.ll_x < rect.ur_x && rect.ll_y < rect.ur_y) {
    _output.get_layout_data().get_density_metal_shapes().emplace_back(layerIndex(layer), rcxRect(rect));
  }
}

void RcxProjection::visitVia(const PhysicalViaPlacement& via, const PhysicalGeometryVisitor& visitor) const
{
  if (via.tech_via) {
    _physical.forEachTechViaGeometry(via.tech_via, via.origin, via.orientation, visitor);
  } else {
    _physical.forEachDesignViaGeometry(via.design_via, via.origin, via.orientation, visitor);
  }
}

void RcxProjection::appendVia(TechViaMasterId tech, DesignViaId design, Point origin, DesignOrientation orientation, ircx::Net* net)
{
  std::map<int32_t, std::vector<ircx::LayerShape>> routing;
  std::vector<ircx::LayerShape> cuts;
  const auto append_shape = [&](TechLayerId layer, Rect rect) {
    const auto index = layerIndex(layer);
    if (!net || net == &_output.get_layout_data().get_special_net()) appendGround(layer, rect);
    if (_physical.layerKind(layer) == GeometryLayerKind::kRouting) {
      appendDensity(layer, rect);
      if (net) routing[index].emplace_back(index, rcxRect(rect));
    } else if (net && _physical.layerKind(layer) == GeometryLayerKind::kCut) {
      cuts.emplace_back(index, rcxRect(rect));
    }
  };
  visitVia({.tech_via = tech, .design_via = design, .origin = origin, .orientation = orientation},
           {.rectangle = [&](const auto& shape) { append_shape(shape.layer, shape.rectangle); },
            .polygon = [&](const auto& shape) {
              for (const auto rect : decomposePolygonToRectangles(shape.points)) append_shape(shape.layer, rect);
            }});
  if (!net || routing.size() != 2 || cuts.empty()) {
    return;
  }
  ircx::Via via;
  via.set_via_name(ircx::escapeSPEFName(_physical.viaName(tech, design)));
  via.set_point(rcxPoint(origin));
  const auto bounds = [](auto& shapes) {
    auto box = shapes.front().get_shape();
    for (auto& shape : shapes) {
      boost::polygon::encompass(box, shape.get_shape());
    }
    return ircx::LayerShape(shapes.front().get_layer_idx(), box);
  };
  // One placement joins two electrical nodes. Disjoint enclosures are not
  // conducting across their gap, and cuts contribute parallel resistances.
  via.set_bottom_layer_shape(routing.begin()->second.front());
  via.set_top_layer_shape(routing.rbegin()->second.front());
  for (const auto& [layer, faces] : routing) {
    auto& extra = via.get_additional_enclosures();
    extra.insert(extra.end(), faces.begin() + 1, faces.end());
  }
  via.set_cut_layer_shape(bounds(cuts));
  if (cuts.size() > 1) {
    for (const auto& cut : cuts) via.get_cut_rects().push_back(cut.get_shape());
  }
  net->get_via_list().push_back(std::move(via));
}

void RcxProjection::loadWires(DesignNetId net_id, ircx::Net& net, bool special)
{
  const auto& routing = _physical.design().routingStorage();
  const bool grounded = &net == &_output.get_layout_data().get_special_net();
  if (_physical.nonDefaultRule(net_id)) net.mark_ndr_routing();
  const auto add_patch = [&](TechLayerId layer, Rect rect) {
    auto& patch = net.get_patch_list().emplace_back();
    patch.set_layer_idx(layerIndex(layer));
    patch.set_shape(rcxRect(rect));
    if (special) appendDensity(layer, rect);
    if (grounded) appendGround(layer, rect);
  };
  routing.forEachNetWireShape(net_id, [&](auto, const auto&, auto id, const auto& shape, const auto*) {
    const TechLayerId layer{shape.layer.entity()};
    if (special) net.set_has_special_routing(true);
    if (shape.flags & DesignWirePathFlag::kHasTaperRule) net.mark_ndr_routing();
    if (const auto* path = std::get_if<DesignRouteSegment>(&shape.geometry)) {
      if (special && path->begin.position == path->end.position) return;
      if (special && path->begin.position.x != path->end.position.x && path->begin.position.y != path->end.position.y) {
        throw std::invalid_argument("iRCX does not support nonorthogonal special routing on "
                                    + _physical.design().netlistStorage().net(net_id).name);
      }
      const auto bounds = routing.shapeBoundingBox(id);
      auto& segment = net.get_segment_list().emplace_back();
      segment.set_layer_idx(layerIndex(layer));
      // RCX assigns coupling nodes in traversal order. Match the ascending
      // regular DEF axes without reversing stored paths or their extensions.
      auto begin = path->begin.position;
      auto end = path->end.position;
      if (!special && ((begin.x == end.x && begin.y > end.y) || (begin.y == end.y && begin.x > end.x))) {
        std::swap(begin, end);
      }
      segment.set_start_point(rcxPoint(begin));
      segment.set_end_point(rcxPoint(end));
      segment.set_shape(rcxRect(bounds));
      if (special) appendDensity(layer, bounds);
      if (grounded) appendGround(layer, bounds);
    } else if (const auto* rect = std::get_if<DesignRoutePatch>(&shape.geometry)) {
      add_patch(layer, rect->rectangle);
    } else if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry)) {
      forEachRouteViaPlacement(*via, [&](const auto& via) {
        appendVia(via.tech_via, via.design_via, via.origin, via.orientation, &net);
      });
    }
  });
  if (special) {
    routing.forEachNetGeometry(net_id, {
        .rectangle = [&](const auto& rect) {
          net.set_has_special_routing(true);
          add_patch(TechLayerId{rect.layer.entity()}, rect.rectangle);
        },
        .polygon = [&](const auto& polygon) {
          net.set_has_special_routing(true);
          for (const auto rect : decomposePolygonToRectangles(polygon.points)) add_patch(TechLayerId{polygon.layer.entity()}, rect);
        },
        .via = [&](const auto& via) {
          net.set_has_special_routing(true);
          for (const auto origin : via.origins) appendVia(via.tech_via, via.design_via, origin, via.orientation, &net);
        }});
  }
}

void RcxProjection::loadDensityGeometry()
{
  auto& layout = _output.get_layout_data();
  auto& pin_context = layout.get_grounded_pin_context_shapes();
  auto& obs_context = layout.get_obs_context_shapes();
  pin_context.clear();
  obs_context.clear();
  const auto& corners = RCXDM.getConfig().corner_list;
  const bool collect_pattern_context = std::any_of(corners.begin(), corners.end(), [](const auto& corner) {
    return corner.get_pattern_cap_config().enabled();
  });

  auto* context = collect_pattern_context ? &pin_context : nullptr;
  bool grounded = false;
  bool obstruction = false;
  const auto append = [&](TechLayerId layer, Rect rect) {
    if (!obstruction) appendDensity(layer, rect);
    if (grounded) appendGround(layer, rect, context);
  };
  const PhysicalGeometryVisitor shapes{
      .rectangle = [&](const auto& shape) { append(shape.layer, shape.rectangle); },
      .polygon = [&](const auto& shape) {
        for (const auto rect : decomposePolygonToRectangles(shape.points)) append(shape.layer, rect);
      }};
  auto visitor = shapes;
  visitor.via = [&](const auto& via) { visitVia(via, shapes); };
  _physical.forEachInstanceTerm([&](auto id, const auto& pin) {
    if (_physical.isPlaced(pin.instance)) {
      // Preserve explicit supply geometry on dual-connected pins. A broad
      // wildcard is only a fallback for pins without a regular connection.
      const auto special = pin.net ? pin.special_net : _physical.design().netlistStorage().specialNetForInstanceTerm(id);
      grounded = isGrounded(pin.net, special);
      _physical.forEachPlacedInstancePinGeometry(id, visitor);
    }
  });
  context = nullptr;
  _physical.forEachBlockTerm([&](auto id, const auto& pin) {
    grounded = isGrounded(pin.net, pin.special_net);
    _physical.forEachIoPinGeometry(id, visitor);
  });
  grounded = true;
  obstruction = true;
  context = collect_pattern_context ? &obs_context : nullptr;
  _physical.forEachInstance([&](auto id, const auto&, auto) {
    if (_physical.isPlaced(id)) _physical.forEachPlacedMasterObstructionGeometry(id, visitor);
  });
  context = nullptr;
  obstruction = false;
  const auto& fills = _physical.design().fillStorage();
  for (const auto id : fills.fills()) {
    const auto& fill = fills.fill(id);
    forEachGeometryRect(fill.geometry, [&](Rect rect) { append(fill.layer, rect); });
    for (const auto origin : fill.origins) {
      appendVia(fill.tech_via, fill.design_via, origin, DesignOrientation::kN, nullptr);
    }
  }
}

void RcxProjection::load()
{
  auto& layout = _output.get_layout_data();
  if (_physical.hasDesignInfo()) layout.set_design_name(_physical.designInfo().name);
  layout.set_dbu_per_micron(_physical.databaseUnitsPerMicron());
  if (_physical.hasDieArea()) layout.set_die_shape(rcxRect(_physical.dieBounds()));
  loadLayers();

  auto& names = _output.get_spef_name_data();
  _physical.forEachBlockTerm([&](auto, const auto& port) {
    if (isSupply(port.use) || isGrounded(port.net, port.special_net)) return;
    names.get_port_name_list().push_back(ircx::escapeSPEFName(port.name));
    const auto direction = port.direction == DesignBlockTermDirection::kInput ? ircx::Direction::kInput
                           : port.direction == DesignBlockTermDirection::kOutput ? ircx::Direction::kOutput : ircx::Direction::kInOut;
    names.get_port_direction_list().push_back(direction);
  });
  _physical.forEachInstance([&](auto, const auto& instance, auto) {
    const auto name = ircx::escapeSPEFName(instance.name);
    names.get_instance_name_list().push_back(name);
    names.get_instance_name_to_cell_name_map().emplace(name, ircx::escapeSPEFName(_physical.master(instance.master).name));
  });
  // DEF NETS and SPECIALNETS are separate EccDB records. A signal can
  // span both sections, while PG conductors belong to the ground model.
  const auto& netlist = _physical.design().netlistStorage();
  const auto load_net = [&](DesignNetId regular, DesignNetId special) {
    if (isGrounded(regular, special)) {
      if (regular) loadWires(regular, layout.get_special_net(), false);
      if (special) loadWires(special, layout.get_special_net(), true);
      return;
    }
    const auto name = ircx::escapeSPEFName(netlist.net(regular ? regular : special).name);
    names.get_net_name_list().push_back(name);
    auto& nets = layout.get_net_list();
    const auto index = static_cast<int32_t>(nets.size());
    auto& net = nets.emplace_back();
    net.set_net_idx(index);
    net.set_net_name(name);
    loadPins(regular, special, net);
    if (regular) loadWires(regular, net, false);
    if (special) loadWires(special, net, true);
  };
  _physical.forEachRegularNet([&](auto id, const auto& source) { load_net(id, netlist.findSpecialNet(source.name)); });
  _physical.forEachSpecialNet([&](auto id, const auto& source) {
    if (!netlist.findRegularNet(source.name)) load_net({}, id);
  });
  loadDensityGeometry();
}

class EccdbRcxSource final : public ircx::RCXDesignSource
{
 public:
  explicit EccdbRcxSource(const DatabaseContext& context) : _context(context) {}
  void wrapDatabase(ircx::Database& database) override { RcxProjection(_context, database).load(); }

 private:
  const DatabaseContext& _context;
};

}  // namespace

void bindRcxSource(ircx::RCXInterface& interface, DatabaseContext* context)
{
  interface.setDesignSource(context ? std::make_shared<EccdbRcxSource>(*context) : nullptr);
}

}  // namespace eccdb::adapters

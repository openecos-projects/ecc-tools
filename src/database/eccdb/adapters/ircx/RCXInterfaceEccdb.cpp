// SPDX-License-Identifier: MulanPSL-2.0
#include "RCXInterfaceEccdb.h"

#include <algorithm>
#include <map>
#include <memory>
#include <stdexcept>

#include "Database.hpp"
#include "RCXInterface.hpp"
#include "SPEFSanitizer.hpp"
#include "design/DesignStore.h"
#include "geometry/PolygonRectDecomposer.h"
#include "service/geometry/PhysicalDesignService.h"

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

ircx::Direction pinDirection(DesignIoPinDirection direction)
{
  switch (direction) {
    case DesignIoPinDirection::kInput: return ircx::Direction::kInput;
    case DesignIoPinDirection::kOutput: return ircx::Direction::kOutput;
    case DesignIoPinDirection::kInOut:
    case DesignIoPinDirection::kFeedThru: return ircx::Direction::kInOut;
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
  void loadPins(DesignNetId net_id, ircx::Net& net);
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
    _physical.forEachTrackGrid(id, [&](auto, const auto& grid) {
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

void RcxProjection::loadPins(DesignNetId net_id, ircx::Net& net)
{
  auto& pins = net.get_pin_list();
  std::vector<unsigned> priority;
  const auto append_pin = [&](std::string name, ircx::Direction direction, unsigned driver_priority, auto collect) {
    ircx::Pin pin;
    pin.set_pin_name(std::move(name));
    pin.set_direction(direction);
    const auto append_shape = [&](TechLayerId layer, Rect rect) {
      if (const auto index = layerIndex(layer); index >= 0) {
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
  for (const auto id : netlist.ioPins(net_id)) {
    const auto& port = netlist.ioPin(id);
    const unsigned rank = port.direction == DesignIoPinDirection::kInput ? 1
                          : port.direction == DesignIoPinDirection::kInOut ? 2 : 3;
    append_pin(ircx::escapeSPEFName(port.name), pinDirection(port.direction), rank,
               [&](const auto& visitor) { _physical.forEachIoPinGeometry(id, visitor); });
  }
  netlist.forEachConnectedInstancePin(net_id, [&](auto id) {
    const auto& pin = _physical.instanceTerm(id);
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
  if (!priority.empty()) {
    const auto driver = pins.begin() + std::distance(priority.begin(), std::min_element(priority.begin(), priority.end()));
    std::rotate(pins.begin(), driver, driver + 1);
    pins.front().set_is_driver(true);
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
  // The extraction model represents a single rectangular cut and two
  // rectangular landings. Complex vias still contribute density metal.
  if (!net || routing.size() != 2 || cuts.size() != 1 || routing.begin()->second.size() != 1
      || routing.rbegin()->second.size() != 1) {
    return;
  }
  ircx::Via via;
  via.set_via_name(ircx::escapeSPEFName(_physical.viaName(tech, design)));
  via.set_point(rcxPoint(origin));
  via.set_bottom_layer_shape(routing.begin()->second.front());
  via.set_top_layer_shape(routing.rbegin()->second.front());
  via.set_cut_layer_shape(cuts.front());
  net->get_via_list().push_back(std::move(via));
}

void RcxProjection::loadWires(DesignNetId net_id, ircx::Net& net, bool special)
{
  // The service traverses the compact wire primitives, with width, NDR and
  // flush extensions resolved by routeShapeBounds.
  _physical.forEachNetWireShape(net_id, [&](auto, const auto&, auto id, const auto& shape, const auto*) {
    const TechLayerId layer{shape.layer.entity()};
    if (const auto* path = std::get_if<DesignRouteSegment>(&shape.geometry)) {
      const auto bounds = _physical.routeShapeBounds(id);
      ircx::Segment segment;
      segment.set_layer_idx(layerIndex(layer));
      segment.set_start_point(rcxPoint(path->begin.position));
      segment.set_end_point(rcxPoint(path->end.position));
      segment.set_shape(rcxRect(bounds));
      net.get_segment_list().push_back(std::move(segment));
      if (special) appendDensity(layer, bounds);
    } else if (const auto* rect = std::get_if<DesignRoutePatch>(&shape.geometry)) {
      if (special) {
        appendDensity(layer, rect->rectangle);
      } else {
        ircx::Patch patch;
        patch.set_layer_idx(layerIndex(layer));
        patch.set_shape(rcxRect(rect->rectangle));
        net.get_patch_list().push_back(std::move(patch));
      }
    } else if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry)) {
      const auto& placement = via->via;
      for (uint32_t row = 0; row < placement.rows; ++row) {
        for (uint32_t col = 0; col < placement.columns; ++col) {
          const auto x = int64_t{via->origin.position.x} + int64_t{col} * placement.step_x;
          const auto y = int64_t{via->origin.position.y} + int64_t{row} * placement.step_y;
          if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(y)) {
            throw std::overflow_error("iRCX via array lies outside the DBU coordinate range");
          }
          appendVia(placement.tech_via, placement.design_via, {static_cast<int32_t>(x), static_cast<int32_t>(y)},
                    placement.orientation, special ? nullptr : &net);
        }
      }
    }
  });
  if (special) {
    _physical.forEachNetGeometry(net_id, {
        .rectangle = [&](const auto& rect) { appendDensity(TechLayerId{rect.layer.entity()}, rect.rectangle); },
        .polygon = [&](const auto& polygon) {
          for (const auto rect : decomposePolygonToRectangles(polygon.points)) {
            appendDensity(TechLayerId{polygon.layer.entity()}, rect);
          }
        },
        .via = [&](const auto& via) {
          for (const auto origin : via.origins) {
            appendVia(via.tech_via, via.design_via, origin, via.orientation, nullptr);
          }
        }});
  }
}

void RcxProjection::loadDensityGeometry()
{
  const PhysicalGeometryVisitor shapes{
      .rectangle = [&](const auto& shape) { appendDensity(shape.layer, shape.rectangle); },
      .polygon = [&](const auto& shape) {
        for (const auto rect : decomposePolygonToRectangles(shape.points)) appendDensity(shape.layer, rect);
      }};
  auto visitor = shapes;
  visitor.via = [&](const auto& via) { visitVia(via, shapes); };
  _physical.forEachInstanceTerm([&](auto id, const auto& pin) {
    if (_physical.isPlaced(pin.instance)) {
      _physical.forEachPlacedInstancePinGeometry(id, visitor);
    }
  });
  _physical.forEachBlockTerm([&](auto id, const auto&) { _physical.forEachIoPinGeometry(id, visitor); });
  const auto& fills = _physical.design().fillStorage();
  for (const auto id : fills.fills()) {
    const auto& fill = fills.fill(id);
    for (const auto rect : fill.rectangles) {
      appendDensity(fill.layer, fills.rectangle(rect));
    }
  }
  if (const auto* extensions = _physical.design().floorplanStorage().defExtensions()) {
    for (const auto& fill : extensions->polygon_fills) {
      for (const auto& polygon : fill.geometry.polygons) {
        for (const auto rect : decomposePolygonToRectangles(polygon)) appendDensity(fill.layer, rect);
      }
    }
    for (const auto& fill : extensions->via_fills) {
      for (const auto origin : fill.origins) {
        appendVia(fill.tech_via, fill.design_via, origin, DesignOrientation::kN, nullptr);
      }
    }
  }
}

void RcxProjection::load()
{
  auto& layout = _output.get_layout_data();
  layout.set_design_name(_physical.designInfo().name);
  layout.set_dbu_per_micron(_physical.databaseUnitsPerMicron());
  layout.set_die_shape(rcxRect(_physical.dieBounds()));
  loadLayers();

  auto& names = _output.get_spef_name_data();
  _physical.forEachBlockTerm([&](auto, const auto& port) {
    if (!port.net || (port.flags & DesignIoPinFlag::kSpecial)) return;
    names.get_port_name_list().push_back(ircx::escapeSPEFName(port.name));
    const auto direction = port.direction == DesignIoPinDirection::kInput ? ircx::Direction::kInput
                           : port.direction == DesignIoPinDirection::kOutput ? ircx::Direction::kOutput : ircx::Direction::kInOut;
    names.get_port_direction_list().push_back(direction);
  });
  _physical.forEachInstance([&](auto, const auto& instance, auto) {
    const auto name = ircx::escapeSPEFName(instance.name);
    names.get_instance_name_list().push_back(name);
    names.get_instance_name_to_cell_name_map().emplace(name, ircx::escapeSPEFName(_physical.master(instance.master).name));
  });
  _physical.forEachRegularNet([&](auto id, const auto& source) {
    if (isSupply(source.use)) return;
    const auto name = ircx::escapeSPEFName(source.name);
    names.get_net_name_list().push_back(name);
    auto& nets = layout.get_net_list();
    const auto index = static_cast<int32_t>(nets.size());
    auto& net = nets.emplace_back();
    net.set_net_idx(index);
    net.set_net_name(name);
    loadPins(id, net);
    loadWires(id, net, false);
  });
  _physical.forEachSpecialNet([&](auto id, const auto&) { loadWires(id, layout.get_special_net(), true); });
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

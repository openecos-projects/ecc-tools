// SPDX-License-Identifier: MulanPSL-2.0
#include "DefCutEccdb.h"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include "DCModel.hpp"
#include "DEFCutter.hpp"
#include "design/DesignStore.h"
#include "adapters/common/PolygonRectDecomposer.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/context/DatabaseContext.h"
#include "service/floorplan/FloorplanService.h"
#include "service/fill/FillService.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/instance/InstanceService.h"
#include "service/routing/RoutingService.h"
#include "tech/TechStore.h"

namespace eccdb::adapters {
namespace {

imj::DCRect wrapRect(Rect rect) { return {rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y}; }
Rect unwrapRect(const imj::DCRect& rect) { return {rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()}; }

std::vector<Point> boundary(Rect rect)
{
  return {{rect.ll_x, rect.ll_y}, {rect.ur_x, rect.ll_y}, {rect.ur_x, rect.ur_y}, {rect.ll_x, rect.ur_y}};
}

bool supply(DesignSignalUse use) { return use == DesignSignalUse::kPower || use == DesignSignalUse::kGround; }

template <typename Direction>
imj::DCPinType pinType(Direction direction)
{
  switch (direction) {
    case Direction::kInput: return imj::DCPinType::kInput;
    case Direction::kOutput: return imj::DCPinType::kOutput;
    case Direction::kInOut: return imj::DCPinType::kInout;
    default: return imj::DCPinType::kNone;
  }
}

DesignBlockTermDirection ioDirection(imj::DCPinType type)
{
  switch (type) {
    case imj::DCPinType::kInput: return DesignBlockTermDirection::kInput;
    case imj::DCPinType::kOutput: return DesignBlockTermDirection::kOutput;
    default: return DesignBlockTermDirection::kInOut;
  }
}

class CutSource final : public imj::DCDesignSource
{
 public:
  explicit CutSource(DatabaseContext& context)
      : _context(context), _design(context.design()), _physical(context), _routing(context)
  {
  }

  void wrap(imj::DCModel& model) override;
  void appendIOObstacles(const imj::DCModel& model, imj::DCObstacleMap& obstacles) const override;
  void commit(const imj::DCModel& model) override;

 private:
  void wrapGrid(imj::DCModel& model);
  void wrapObjects(imj::DCModel& model);
  void wrapNet(imj::DCModel& model, DesignNetId id, const DesignNet& net, bool special);
  void wrapRoutes(imj::DCNet& net, DesignNetId id);
  void appendPinShape(std::vector<imj::DCLayerRect>& list, TechLayerId layer, Rect rect) const;
  [[nodiscard]] PhysicalGeometryVisitor pinShapes(std::vector<imj::DCLayerRect>& list) const;
  void commitRouting(const imj::DCModel& model);
  void commitPins(const imj::DCModel& model);
  void commitFloorplan(const imj::DCModel& model);
  void commitConstraints(const imj::DCModel& model);
  void cutDefExtensions(const imj::DCRect& die);

  struct RouteOrigin
  {
    DesignWireId wire;
    ShapeHandle shape;
    DesignNetRectangle special_rectangle;
    DesignNetVia special_via;
  };
  DatabaseContext& _context;
  DesignStore& _design;
  PhysicalDesignService _physical;
  RoutingService _routing;
  std::vector<DesignRowId> _rows;
  std::vector<DesignTrackGridId> _tracks;
  std::vector<DesignGCellGridId> _gcells;
  std::vector<DesignInstanceId> _instances;
  std::vector<DesignBlockTermId> _ports;
  std::vector<DesignNetId> _nets;
  std::vector<DesignFillId> _fills;
  std::vector<DesignRegionId> _regions;
  std::vector<DesignBlockageId> _blockages;
  std::vector<DesignWireId> _original_wires;
  std::vector<std::pair<DesignNetId, DesignNetShapeId>> _special_geometry;
  std::vector<RouteOrigin> _route_origins;
  std::unordered_map<uint64_t, int32_t> _instance_index;
  std::unordered_map<uint64_t, int32_t> _port_index;
};

void CutSource::wrapGrid(imj::DCModel& model)
{
  _physical.forEachRow([&](auto id, const auto& row) {
    auto& grid = model.get_row_list().emplace_back();
    grid.set_source_idx(_rows.size());
    _rows.push_back(id);
    grid.set_origin({row.origin.x, row.origin.y});
    grid.set_count({static_cast<int32_t>(row.repeat_count_x), static_cast<int32_t>(row.repeat_count_y)});
    grid.set_step({row.step_x, row.step_y});
    const auto& site = _physical.site(row.site);
    grid.set_extent(isQuarterTurnOrientation(row.orientation) ? std::array{site.height, site.width}
                                                               : std::array{site.width, site.height});
  });
  const auto set_grid = [](imj::DCGrid& grid, DesignAxis axis, int32_t start, int32_t count, int32_t step) {
    const auto index = axis == DesignAxis::kX ? 0 : 1;
    grid.set_axis(index);
    grid.get_origin()[index] = start;
    grid.get_count()[index] = count;
    grid.get_step()[index] = step;
  };
  _design.floorplanStorage().forEachTrackGrid([&](auto id, const auto& track) {
    auto& grid = model.get_track_list().emplace_back();
    grid.set_source_idx(_tracks.size());
    _tracks.push_back(id);
    set_grid(grid, track.axis, track.start, track.track_count, track.step);
    for (const auto layer : track.layers) grid.layers.push_back(_physical.layerInfo(TechLayerId{layer.entity()}).name);
  });
  _design.floorplanStorage().forEachGCellGrid([&](auto id, const auto& gcell) {
    auto& grid = model.get_gcell_list().emplace_back();
    grid.set_source_idx(_gcells.size());
    _gcells.push_back(id);
    set_grid(grid, gcell.axis, gcell.start, gcell.line_count, gcell.step);
  });
  _physical.forEachRoutingLayer([&](auto id, auto sequence, auto, const auto& info, const auto& value) {
    const auto& rules = _physical.tech().routingLayerStorage();
    int32_t maximum = 0;
    for (const auto rule : rules.spacingRules(id)) maximum = std::max(maximum, rules.rule(rule).min_spacing);
    for (const auto table : rules.prlSpacingTableRules(id)) {
      for (const auto spacing : rules.prlSpacingTableCells(table)) maximum = std::max(maximum, spacing);
    }
    const bool horizontal = value.direction == TechRoutingDirection::kHorizontal;
    const auto pitch = horizontal && value.pitch_y > 0 ? value.pitch_y : value.pitch_x;
    const auto offset = horizontal && (value.flags & TechRoutingLayerFlag::kHasOffsetY) ? value.offset_y : value.offset_x;
    model.routingLayers().emplace(info.name, imj::DCRoutingLayer{
        .order = static_cast<int32_t>(sequence), .horizontal = horizontal,
        .vertical = value.direction == TechRoutingDirection::kVertical,
        .width = value.min_width > 0 ? value.min_width : value.width,
        .area = static_cast<int32_t>(std::clamp<int64_t>(value.area, 0, INT32_MAX)),
        .offset = offset, .pitch = pitch, .max_spacing = maximum,
        .spacing = [this, id](int32_t width, int32_t length) { return _physical.routingSpacing(id, width, length); }});
  });
}

void CutSource::appendPinShape(std::vector<imj::DCLayerRect>& list, TechLayerId layer, Rect rect) const
{
  if (_physical.layerKind(layer) == GeometryLayerKind::kRouting) {
    list.emplace_back(_physical.layerInfo(layer).name, wrapRect(rect));
  }
}

PhysicalGeometryVisitor CutSource::pinShapes(std::vector<imj::DCLayerRect>& list) const
{
  return {.rectangle = [this, &list](const auto& rect) { appendPinShape(list, rect.layer, rect.rectangle); },
          .polygon = [this, &list](const auto& polygon) {
            for (const auto rect : decomposePolygonToRectangles(polygon.points)) appendPinShape(list, polygon.layer, rect);
          }};
}

void CutSource::wrapObjects(imj::DCModel& model)
{
  _physical.forEachInstance([&](auto id, const auto& value, auto) {
    auto& object = model.get_instance_list().emplace_back();
    object.set_source_idx(_instances.size());
    object.set_name(value.name);
    _instance_index.emplace(id.packed(), _instances.size());
    _instances.push_back(id);
    if (_physical.isPlaced(id)) {
      const auto& master = _physical.master(value.master);
      const auto a = _physical.placeInstanceMasterPoint(id, {});
      const auto b = _physical.placeInstanceMasterPoint(id, {static_cast<int32_t>(master.width), static_cast<int32_t>(master.height)});
      object.get_rect_list().emplace_back(std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y));
    }
  });
  _physical.forEachBlockTerm([&](auto id, const auto& port) {
    auto& object = model.get_io_pin_list().emplace_back();
    object.set_source_idx(_ports.size());
    object.set_name(port.name);
    _port_index.emplace(id.packed(), _ports.size());
    _ports.push_back(id);
    std::vector<imj::DCLayerRect> shapes;
    _physical.forEachIoPinGeometry(id, pinShapes(shapes));
    for (const auto& shape : shapes) object.get_rect_list().push_back(shape.get_rect());
  });
  const auto& constraints = _design.constraintStorage();
  for (const auto id : constraints.blockages()) {
    auto& object = model.get_blockage_list().emplace_back();
    object.set_source_idx(_blockages.size());
    _blockages.push_back(id);
    const auto& blockage = constraints.blockage(id);
    for (const auto rectangle : blockage.geometry.rects) object.get_rect_list().push_back(wrapRect(rectangle));
    for (const auto& polygon : blockage.geometry.polygons) {
      for (const auto rect : decomposePolygonToRectangles(polygon.points)) object.get_rect_list().push_back(wrapRect(rect));
    }
  }
  for (const auto id : constraints.regions()) {
    auto& object = model.get_region_list().emplace_back();
    object.set_source_idx(_regions.size());
    _regions.push_back(id);
    for (const auto rectangle : constraints.region(id).rectangles) object.get_rect_list().push_back(wrapRect(rectangle));
  }
  const auto& fills = _design.fillStorage();
  for (const auto id : fills.fills()) {
    const auto& fill = fills.fill(id);
    if (fill.geometry.rects.empty()) continue;
    auto& object = model.get_fill_list().emplace_back();
    object.set_source_idx(_fills.size());
    _fills.push_back(id);
    for (const auto rectangle : fill.geometry.rects) object.get_rect_list().push_back(wrapRect(rectangle));
  }
}

void CutSource::wrapNet(imj::DCModel& model, DesignNetId id, const DesignNet& value, bool special)
{
  auto& net = model.get_net_list().emplace_back();
  net.set_source_idx(_nets.size());
  _nets.push_back(id);
  net.set_name(value.name);
  net.set_is_special(special);
  net.set_is_pg(supply(value.use));
  _physical.forEachNetPin(id, {
      .instance_pin = [&](auto pin_id, const auto& pin, const auto&, const auto& term) {
        auto& connection = net.get_connection_list().emplace_back();
        connection.set_object_idx(_instance_index.at(pin.instance.packed()));
        connection.set_pin_name(term.name);
        auto type = pinType(term.direction);
        if (term.direction == LibraryMasterTermDirection::kOutputTriState) type = imj::DCPinType::kOutput;
        connection.set_pin_type(type);
        if (_physical.isPlaced(pin.instance)) {
          _physical.forEachPlacedInstancePinGeometry(pin_id, pinShapes(connection.get_shape_list()));
        }
        std::vector<imj::DCLayerRect> local_shapes;
        for (auto port : _physical.masterPorts(pin.master_term)) {
          _physical.forEachMasterPinGeometry(port, pinShapes(local_shapes));
        }
        for (const auto& shape : local_shapes) connection.get_layer_name_set().insert(shape.get_layer_name());
      },
      .io_pin = [&](auto pin_id, const auto& pin) {
        auto& connection = net.get_connection_list().emplace_back();
        connection.set_object_idx(_port_index.at(pin_id.packed()));
        connection.set_is_io(true);
        connection.set_pin_name(pin.name);
        connection.set_pin_type(pinType(pin.direction));
        _physical.forEachIoPinGeometry(pin_id, pinShapes(connection.get_shape_list()));
        for (const auto& shape : connection.get_shape_list()) connection.get_layer_name_set().insert(shape.get_layer_name());
      }});
  wrapRoutes(net, id);
}

void CutSource::wrapRoutes(imj::DCNet& net, DesignNetId id)
{
  const auto& storage = _design.routingStorage();
  const auto wires = storage.wireIds(id);
  _original_wires.insert(_original_wires.end(), wires.begin(), wires.end());
  const auto add_route = [&](TechLayerId layer, Rect rect, RouteOrigin origin) -> imj::DCRoute& {
    auto& route = net.get_route_list().emplace_back();
    route.set_segment_idx(_route_origins.size());
    _route_origins.push_back(std::move(origin));
    if (layer) route.set_layer_name(_physical.layerInfo(layer).name);
    route.set_rect(wrapRect(rect));
    return route;
  };
  _design.routingStorage().forEachNetWireShape(id, [&](auto wire, const auto&, auto shape_id, const auto& shape, const auto*) {
    if (std::holds_alternative<DesignRoutePoint>(shape.geometry)) return;
    auto& route = add_route(TechLayerId{shape.layer.entity()}, storage.shapeBoundingBox(shape_id), {.wire = wire, .shape = shape_id});
    if (std::holds_alternative<DesignRouteVia>(shape.geometry)) {
      route.set_via_idx(0);
      static_cast<void>(storage.forEachViaLayerBounds(shape_id, [&](auto layer, auto bounds) {
        appendPinShape(route.get_via_shape_list(), layer, bounds);
      }));
    }
  });
  for (const auto& shape : storage.netShapes(id)) _special_geometry.emplace_back(id, shape.id);
  _design.routingStorage().forEachNetGeometry(id, {
      .rectangle = [&](const auto& value) {
        add_route(TechLayerId{value.layer.entity()}, value.rectangle, {.special_rectangle = value});
      },
      .polygon = [&](const auto& value) {
        const auto rects = decomposePolygonToRectangles(value.points);
        for (const auto rect : rects) add_route(TechLayerId{value.layer.entity()}, rect,
            {.special_rectangle = {.layer = value.layer, .route_status = value.route_status, .flags = value.flags,
                                    .mask = value.mask, .shield_net = value.shield_net, .shape = value.shape}});
      },
      .via = [&](const auto& value) {
        for (const auto origin : value.origins) {
          auto via = value;
          via.origins = {origin};
          auto& route = add_route({}, storage.viaPlacementBounds(via.tech_via, via.design_via, origin, via.orientation),
                                  {.special_via = via});
          route.set_via_idx(0);
          const auto visitor = pinShapes(route.get_via_shape_list());
          if (via.tech_via) _physical.forEachTechViaGeometry(via.tech_via, origin, via.orientation, visitor);
          else _physical.forEachDesignViaGeometry(via.design_via, origin, via.orientation, visitor);
        }
      }});
}

void CutSource::wrap(imj::DCModel& model)
{
  if (_physical.design().netlistStorage().findUnmodeledRouting())
    throw std::invalid_argument("cut_def cannot preserve unmodeled routing");
  model.set_design_name(_physical.designInfo().name);
  model.set_micron_dbu(_physical.databaseUnitsPerMicron());
  model.set_input_die(wrapRect(_physical.dieBounds()));
  const auto corners = _physical.dieBoundary();
  const auto box = _physical.dieBounds();
  const auto is_corner = [&](Point point) {
    return (point.x == box.ll_x || point.x == box.ur_x) && (point.y == box.ll_y || point.y == box.ur_y);
  };
  if ((corners.size() != 2 && corners.size() != 4) || !std::ranges::all_of(corners, is_corner)
      || !model.get_input_die().isValid() || model.get_micron_dbu() <= 0) {
    throw std::invalid_argument("cut_def requires a rectangular die with positive database units");
  }
  model.manufacturingGrid() = std::max(_physical.manufacturingGrid().value_or(1), 1);
  wrapGrid(model);
  wrapObjects(model);
  _physical.forEachRegularNet([&](auto id, const auto& net) { wrapNet(model, id, net, false); });
  _physical.forEachSpecialNet([&](auto id, const auto& net) { wrapNet(model, id, net, true); });
}

void CutSource::appendIOObstacles(const imj::DCModel& model, imj::DCObstacleMap& obstacles) const
{
  std::vector<imj::DCLayerRect> shapes;
  const auto visitor = pinShapes(shapes);
  for (const auto& object : model.get_instance_list()) {
    const auto id = _instances.at(object.get_source_idx());
    if (!object.get_retained() || !_physical.isPlaced(id)) continue;
    _physical.forEachPlacedMasterObstructionGeometry(id, visitor);
    for (const auto term : _physical.instanceTerms(id)) _physical.forEachPlacedInstancePinGeometry(term, visitor);
  }
  for (const auto& object : model.get_io_pin_list()) {
    if (object.get_retained()) _physical.forEachIoPinGeometry(_ports.at(object.get_source_idx()), visitor);
  }
  for (const auto& shape : shapes) obstacles[shape.get_layer_name()].push_back(shape.get_rect());
  for (const auto& object : model.get_fill_list()) {
    const auto layer = _design.fillStorage().fill(_fills.at(object.get_source_idx())).layer;
    auto& rects = obstacles[_physical.layerInfo(layer).name];
    rects.insert(rects.end(), object.get_rect_list().begin(), object.get_rect_list().end());
  }
  for (const auto& object : model.get_blockage_list()) {
    const auto& value = _design.constraintStorage().blockage(_blockages.at(object.get_source_idx()));
    if (value.kind != DesignBlockageKind::kRouting) continue;
    auto& rects = obstacles[_physical.layerInfo(TechLayerId{value.layer.entity()}).name];
    rects.insert(rects.end(), object.get_rect_list().begin(), object.get_rect_list().end());
  }
}

void CutSource::commitRouting(const imj::DCModel& model)
{
  std::map<uint64_t, DesignWireId> wires;
  std::vector<std::pair<DesignNetId, DesignNetShapeId>> created;
  try {
    for (const auto& net : model.get_net_list()) {
      if (!net.get_retained()) continue;
      const auto target = _nets.at(net.get_source_idx());
      for (const auto& item : net.get_route_list()) {
        if (!item.get_retained()) continue;
        const auto& source = _route_origins.at(item.get_segment_idx());
        if (item.get_via_idx() >= 0 && !source.wire) {
          auto& record = created.emplace_back(target, DesignNetShapeId{});
          record.second = _design.routingStorage().appendNetShape(target, source.special_via);
          continue;
        }
        const auto layer = TechRoutingLayerId{_physical.tech().findLayer(item.get_layer_name()).entity()};
        const auto rect = unwrapRect(item.get_rect());
        if (item.get_via_idx() < 0 && net.get_is_special()) {
          auto value = source.special_rectangle;
          if (source.wire) {
            const auto& wire = _routing.wire(source.wire);
            value.route_status = wire.status;
            value.shield_net = _design.routingStorage().shieldNet(wire);
          }
          value.layer = layer;
          value.rectangle = rect;
          auto& record = created.emplace_back(target, DesignNetShapeId{});
          record.second = _design.routingStorage().appendNetShape(target, std::move(value));
          continue;
        }
        const auto [wire, insert] = wires.try_emplace(source.wire.packed());
        if (insert) {
          const auto& old = _routing.wire(source.wire);
          wire->second = _routing.createWire({.net = target, .status = old.status, .shield_net = old.shield_net});
        }
        if (item.get_via_idx() >= 0) {
          auto value = _routing.shape(source.shape);
          value.wire = wire->second;
          const auto* attributes = _routing.shapeAttributes(source.shape);
          static_cast<void>(_routing.createShape(wire->second, value, attributes ? std::optional{*attributes} : std::nullopt));
        } else {
          static_cast<void>(_routing.createShape(wire->second, {.wire = wire->second, .layer = layer,
              .geometry = DesignRoutePatch{.anchor = {.position = {rect.ll_x, rect.ll_y}}, .rectangle = rect}}));
        }
      }
    }
  } catch (...) {
    for (const auto& [net, id] : created) static_cast<void>(_routing.destroyNetShape(net, id));
    for (const auto& [old, id] : wires) if (id) static_cast<void>(_routing.destroyWire(id));
    throw;
  }
  for (const auto id : _original_wires) static_cast<void>(_routing.destroyWire(id));
  for (const auto& [net, id] : _special_geometry) static_cast<void>(_routing.destroyNetShape(net, id));
}

void CutSource::commitPins(const imj::DCModel& model)
{
  ConnectivityService connectivity(_context);
  FloorplanService floorplan(_context);
  for (const auto& object : model.get_io_pin_list()) {
    if (!object.get_retained()) static_cast<void>(connectivity.deleteBlockTerm(_ports.at(object.get_source_idx())));
  }
  for (const auto& pin : model.get_cut_pin_list()) {
    const auto& net = model.get_net_list().at(pin.get_net_idx());
    const auto net_id = _nets.at(net.get_source_idx());
    std::vector<DesignBlockPin> ports;
    for (const auto& shape : pin.get_shape_list()) {
      const auto rect = unwrapRect(shape.get_rect());
      const Point origin{rect.ll_x, rect.ll_y};
      ports.push_back({.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
                       .placement_status = DesignPlacementStatus::kFixed, .origin = origin,
                       .rectangles = {{.layer = _physical.tech().findLayer(shape.get_layer_name()),
                                        .rectangle = {0, 0, rect.ur_x - rect.ll_x, rect.ur_y - rect.ll_y}}}});
    }
    if (pin.get_source_idx() >= 0) {
      static_cast<void>(floorplan.replaceAllBlockPinPorts(_ports.at(pin.get_source_idx()), std::move(ports)));
    } else {
      const auto owner = connectivity.createBlockTerm(
          {.name = pin.get_name(), .direction = ioDirection(pin.get_type()), .use = _design.netlistStorage().net(net_id).use}, std::move(ports));
      connectivity.connect(owner, net_id);
    }
  }
}

void CutSource::commitFloorplan(const imj::DCModel& model)
{
  FloorplanService floorplan(_context);
  auto& store = _design.floorplanStorage();
  floorplan.setDieArea({.boundary = boundary(unwrapRect(model.get_die()))});
  if (_physical.hasCoreArea()) {
    const auto clipped = model.get_die().intersect(wrapRect(_physical.coreBounds()));
    floorplan.setCoreArea({.boundary = boundary(unwrapRect(clipped.isValid() ? clipped : model.get_die()))});
  }
  std::vector<DesignRow> rows;
  for (const auto& grid : model.get_row_list()) {
    if (grid.get_count()[0] <= 0 || grid.get_count()[1] <= 0) continue;
    auto row = store.row(_rows.at(grid.get_source_idx()));
    row.origin = {grid.get_origin()[0], grid.get_origin()[1]};
    row.repeat_count_x = grid.get_count()[0];
    row.repeat_count_y = grid.get_count()[1];
    rows.push_back(std::move(row));
  }
  static_cast<void>(floorplan.replaceRows(std::move(rows)));
  std::vector<DesignTrackGrid> tracks;
  for (const auto& grid : model.get_track_list()) {
    const auto axis = grid.get_axis();
    if (grid.get_count()[axis] <= 0) continue;
    auto track = store.trackGrid(_tracks.at(grid.get_source_idx()));
    track.start = grid.get_origin()[axis];
    track.track_count = grid.get_count()[axis];
    tracks.push_back(std::move(track));
  }
  static_cast<void>(floorplan.replaceTrackGrids(std::move(tracks)));
  std::vector<DesignGCellGrid> gcells;
  for (const auto& grid : model.get_gcell_list()) {
    const auto axis = grid.get_axis();
    if (grid.get_count()[axis] <= 0) continue;
    auto cell = store.gcellGrid(_gcells.at(grid.get_source_idx()));
    cell.start = grid.get_origin()[axis];
    cell.line_count = grid.get_count()[axis];
    gcells.push_back(std::move(cell));
  }
  static_cast<void>(floorplan.replaceGCellGrids(std::move(gcells)));
}

void CutSource::commitConstraints(const imj::DCModel& model)
{
  auto& store = _design.constraintStorage();
  for (const auto& object : model.get_blockage_list()) {
    const auto id = _blockages.at(object.get_source_idx());
    if (!store.contains(id)) continue;
    if (!object.get_retained()) {
      static_cast<void>(store.destroyBlockage(id));
      continue;
    }
    const auto& source = store.blockage(id);
    DesignBlockage value{.kind = source.kind, .flags = source.flags, .layer = source.layer,
                             .component = source.component, .partial = source.partial, .spacing = source.spacing,
                             .design_rule_width = source.design_rule_width, .mask = source.mask};
    for (const auto& rect : object.get_rect_list()) value.geometry.rects.push_back(unwrapRect(rect));
    store.updateBlockage(id, std::move(value));
  }
  for (const auto& object : model.get_region_list()) {
    const auto id = _regions.at(object.get_source_idx());
    if (!object.get_retained()) {
      for (const auto group_id : store.groups()) {
        const auto& group = store.group(group_id);
        if (group.region == id) static_cast<void>(store.destroyGroup(group_id));
      }
      for (const auto instance_id : _instances) {
        if (!_design.netlistStorage().contains(instance_id)) continue;
        auto instance = _design.netlistStorage().instance(instance_id);
        if (instance.region != id) continue;
        instance.region = {};
        instance.flags &= ~DesignInstanceFlag::kHasRegion;
        InstanceService(_context).update(instance_id, std::move(instance));
      }
      static_cast<void>(store.destroyRegion(id));
      continue;
    }
    const auto& source = store.region(id);
    DesignRegion value{.name = source.name, .type = source.type};
    for (const auto& rect : object.get_rect_list()) value.rectangles.push_back(unwrapRect(rect));
    store.updateRegion(id, std::move(value));
  }
  FillService fill_service(_context);
  auto& fills = _design.fillStorage();
  for (const auto& object : model.get_fill_list()) {
    const auto id = _fills.at(object.get_source_idx());
    auto fill = fills.fill(id);
    if (!object.get_retained() && fill.geometry.polygons.empty()) {
      static_cast<void>(fill_service.destroyFill(id));
      continue;
    }
    fill.geometry.rects.clear();
    if (object.get_retained()) {
      for (const auto& rect : object.get_rect_list()) fill.geometry.rects.push_back(unwrapRect(rect));
    }
    fill_service.updateFill(id, std::move(fill));
  }

}

void CutSource::cutDefExtensions(const imj::DCRect& die)
{
  FillService fill_service(_context);
  auto& fills = _design.fillStorage();
  for (const auto id : fills.fills()) {
    auto fill = fills.fill(id);
    if (fill.isVia()) {
      std::erase_if(fill.origins, [&](Point origin) {
        return !die.contains(wrapRect(_design.routingStorage().viaPlacementBounds(
            fill.tech_via, fill.design_via, origin, DesignOrientation::kN)));
      });
    } else if (!fill.geometry.polygons.empty()) {
      std::vector<Polygon> pieces;
      for (const auto& polygon : fill.geometry.polygons) {
        for (const auto rect : decomposePolygonToRectangles(polygon.points)) {
          const auto part = die.intersect(wrapRect(rect));
          if (part.isValid()) pieces.push_back(Polygon{boundary(unwrapRect(part))});
        }
      }
      fill.geometry.polygons = std::move(pieces);
    } else {
      continue;
    }
    if (fill.origins.empty() && fill.geometry.empty()) {
      static_cast<void>(fill_service.destroyFill(id));
    } else {
      fill_service.updateFill(id, std::move(fill));
    }
  }
  auto& store = _design.floorplanStorage();
  if (!store.defExtensions()) return;
  auto& extensions = store.editDefExtensions();
  const auto clipped = [&](Rect rect) { return die.intersect(wrapRect(rect)); };
  for (auto& slot : extensions.slots) {
    std::vector<Rect> retained;
    const auto keep = [&](Rect rect) {
      const auto part = clipped(rect);
      if (part.isValid()) retained.push_back(unwrapRect(part));
    };
    for (const auto rect : slot.geometry.rects) keep(rect);
    for (const auto& polygon : slot.geometry.polygons) {
      for (const auto rect : decomposePolygonToRectangles(polygon.points)) keep(rect);
    }
    slot.geometry.rects = std::move(retained);
    slot.geometry.polygons.clear();
  }
  std::erase_if(extensions.slots, [](const auto& slot) { return slot.geometry.rects.empty(); });
  const auto& netlist = _design.netlistStorage();
  std::erase_if(extensions.pin_properties, [&](const auto& pin) {
    return pin.instance == "PIN" ? !netlist.findBlockTerm(pin.pin) : !netlist.findInstance(pin.instance);
  });
}

void CutSource::commit(const imj::DCModel& model)
{
  for (const auto& net : model.get_net_list()) {
    if (net.get_retained() && net.get_removed_pin_num() != 0
        && (_design.netlistStorage().net(_nets.at(net.get_source_idx())).flags & DesignNetFlag::kMustJoin)) {
      throw std::invalid_argument("cut_def cannot synthesize a port for a removed MUSTJOIN endpoint");
    }
  }
  const auto guard = _context.writeGuard();
  commitRouting(model);
  commitPins(model);
  ConnectivityService connectivity(_context);
  for (const auto& net : model.get_net_list()) {
    if (!net.get_retained()) static_cast<void>(connectivity.deleteNet(_nets.at(net.get_source_idx())));
  }
  InstanceService instances(_context);
  for (const auto& object : model.get_instance_list()) {
    if (!object.get_retained()) static_cast<void>(instances.destroy(_instances.at(object.get_source_idx())));
  }
  commitFloorplan(model);
  commitConstraints(model);
  cutDefExtensions(model.get_die());
  auto info = _physical.designInfo();
  info.name += "_cut";
  _design.globalStorage().setInfo(std::move(info));
  _context.notifyAfter({.domains = DatabaseChangeDomain::kFloorplan | DatabaseChangeDomain::kGeometry
                                   | DatabaseChangeDomain::kConstraints});
}

}  // namespace

void cutMjDef(DatabaseContext& context, imj::MJConfigMap& config)
{
  CutSource source(context);
  imj::DEFCutter::initInst();
  struct CutterScope
  {
    ~CutterScope() { imj::DEFCutter::destroyInst(); }
  } cutter_scope;
  MJDC.cut(config, &source);
}
}  // namespace eccdb::adapters

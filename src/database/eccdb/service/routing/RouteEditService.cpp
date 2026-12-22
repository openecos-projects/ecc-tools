// SPDX-License-Identifier: MulanPSL-2.0
#include <cctype>

#include "connectivity/ConnectivityService.h"
#include "routing/RouteEditDetail.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace route_edit {

TechRoutingLayerId routingLayer(const PhysicalDesignService& physical, std::string_view name)
{
  const auto layer = physical.tech().findLayer(name);
  if (!layer || physical.layerKind(layer) != GeometryLayerKind::kRouting)
    throw std::invalid_argument("Expected a routing layer: " + std::string(name));
  return TechRoutingLayerId{layer.entity()};
}

namespace {
using Kind = RouteEditKind;

bool editableKind(const DesignRouteShape& shape)
{
  return std::holds_alternative<DesignRouteSegment>(shape.geometry) || std::holds_alternative<DesignRouteVia>(shape.geometry);
}

void checkPoints(Point a, Point b)
{
  if ((a.x == b.x) == (a.y == b.y))
    throw std::invalid_argument("Wire must be orthogonal and nonzero");
}

void checkWidth(const PhysicalDesignService& physical, TechRoutingLayerId layer, int32_t width)
{
  const auto& rule = physical.routingLayer(layer);
  if (width <= 0 || width < rule.min_width || (rule.max_width > 0 && width > rule.max_width))
    throw std::invalid_argument("Invalid wire width for routing layer");
}

// Invert segmentBounds, including explicit DEF extensions and odd widths.
int32_t fitBox(DesignRouteSegment& segment, Rect box, bool special)
{
  auto& a = segment.begin;
  auto& b = segment.end;
  checkPoints(a.position, b.position);
  if (!box.hasArea())
    throw std::invalid_argument("Expected a positive new_bbox");
  const bool horizontal = a.position.y == b.position.y;
  const bool forward = horizontal ? a.position.x < b.position.x : a.position.y < b.position.y;
  auto& lo = forward ? a : b;
  auto& hi = forward ? b : a;
  const auto width = checkedDbu(horizontal ? int64_t{box.ur_y} - box.ll_y : int64_t{box.ur_x} - box.ll_x);
  const auto center = checkedDbu(int64_t{horizontal ? box.ll_y : box.ll_x} + width / 2);
  auto extension = [special](const DesignWirePoint& p, int32_t half) -> int64_t {
    if (p.flags & DesignWirePointFlag::kHasExtension)
      return p.extension;
    return special ? 0 : half;
  };
  const auto start = checkedDbu((horizontal ? box.ll_x : box.ll_y) + extension(lo, width / 2));
  const auto end = checkedDbu((horizontal ? box.ur_x : box.ur_y) - extension(hi, width - width / 2));
  if (start >= end)
    throw std::invalid_argument("new_bbox too short for wire extensions");
  lo.position = horizontal ? Point{start, center} : Point{center, start};
  hi.position = horizontal ? Point{end, center} : Point{center, end};
  return width;
}

struct Batch
{
  DatabaseContext& context;
  PhysicalDesignService physical{context};
  RoutingService routing{context};
  const DesignRoutingStorage& storage = physical.design().routingStorage();
  const DesignNetlistStorage& nets = physical.design().netlistStorage();
  Changes changes;
  // Status is wire-level. Splitting one primitive changes its compact handle.
  // Keep both directions so later ops can still address the original handle.
  std::unordered_map<uint64_t, ShapeHandle> current;
  std::unordered_map<uint64_t, ShapeHandle> original;

  ShapeHandle target(const RouteEditOperation& op) const
  {
    ShapeHandle found;
    auto match = [&](ShapeHandle id) {
      if (!storage.contains(id))
        return;
      const auto shape = storage.shape(id);
      const auto net = storage.wire(shape.wire).net;
      if (nets.isSpecialNet(net) != op.special || (!op.net.empty() && nets.net(net).name != op.net))
        return;
      const bool via = std::holds_alternative<DesignRouteVia>(shape.geometry);
      if (!editableKind(shape) || (op.kind != Kind::kSetStatus && via != (op.kind == Kind::kMoveVia || op.kind == Kind::kRemoveVia)))
        return;
      if (op.bbox && storage.shapeBoundingBox(id) != *op.bbox)
        return;
      if (!op.layer.empty()) {
        const auto layer = physical.tech().findLayer(op.layer);
        bool matches = layer && layer.entity() == shape.layer.entity();
        if (via && layer && !matches)
          static_cast<void>(storage.forEachViaLayerBounds(
              id, [&](TechLayerId l, Rect) { matches |= l == layer; }, true));
        if (!matches)
          return;
      }
      if (found)
        throw std::invalid_argument("target_ambiguous");
      found = id;
    };
    if (op.shape_id) {
      auto it = current.find(op.shape_id->packed());
      match(it == current.end() ? *op.shape_id : it->second);
    } else {
      const auto net = op.special ? nets.findSpecialNet(op.net) : nets.findRegularNet(op.net);
      if (net)
        for (auto wire : storage.wireIds(net))
          storage.forEachShapeId(wire, match);
    }
    if (!found)
      throw std::invalid_argument("target_not_found");
    return found;
  }

  DesignNetId add(const RouteEditOperation& op)
  {
    if (op.net.empty())
      throw std::invalid_argument("Missing net name");
    auto net = op.special ? nets.findSpecialNet(op.net) : nets.findRegularNet(op.net);
    if (!net) {
      auto name = op.net;
      std::ranges::transform(name, name.begin(), [](unsigned char c) { return std::tolower(c); });
      const bool ground = name.find("vss") != std::string::npos || name.find("gnd") != std::string::npos;
      const auto use = op.special ? (ground ? DesignSignalUse::kGround : DesignSignalUse::kPower) : DesignSignalUse::kSignal;
      net = ConnectivityService{context}.createNet({.name = op.net, .use = op.net_use.value_or(use)}, op.special);
    } else if (op.net_use && nets.net(net).use != *op.net_use) {
      throw std::invalid_argument("net_use conflicts with existing net");
    }
    const auto wire = routing.createWire({.net = net, .status = op.status.value_or(DesignWireStatus::kRouted)});
    auto append = [&](DesignRouteShape shape, int32_t width) {
      shape.wire = wire;
      std::optional<DesignRouteShapeAttributes> attrs;
      if (op.special) {
        shape.flags = DesignWirePathFlag::kHasWidth | DesignWirePathFlag::kHasShape;
        attrs = DesignRouteShapeAttributes{.width = width, .shape = op.shape.empty() ? "STRIPE" : op.shape};
      }
      const auto id = routing.createShape(wire, shape, attrs);
      changes.emplace(id.packed(), Change{net, {}, id});
    };
    if (op.kind == Kind::kAddVia) {
      for (const auto& shape : vias(context, op))
        append(shape, 0);
    } else {
      if (op.points.size() < 2)
        throw std::invalid_argument("Missing wire points");
      const auto layer = routingLayer(physical, op.layer);
      for (size_t i = 1; i < op.points.size(); ++i) {
        checkPoints(op.points[i - 1], op.points[i]);
        DesignRouteShape shape{.wire = wire, .layer = layer, .geometry = DesignRouteSegment{{op.points[i - 1]}, {op.points[i]}}};
        const auto width = op.special ? op.width.value_or(physical.routingLayer(layer).width) : storage.segmentWidth(shape, nullptr);
        if (op.width && width != *op.width)
          throw std::invalid_argument("regular_wire_custom_width_unsupported");
        checkWidth(physical, layer, width);
        append(shape, width);
      }
    }
    return net;
  }

  void erase(ShapeHandle id, DesignWireId wire)
  {
    if (!routing.destroyShape(id))
      throw std::logic_error("Cannot retire route shape");
    if (storage.shapeIds(wire).empty() && !routing.destroyWire(wire))
      throw std::logic_error("Cannot retire empty wire");
  }

  DesignNetId edit(const RouteEditOperation& op)
  {
    if (op.status && *op.status != DesignWireStatus::kRouted && *op.status != DesignWireStatus::kFixed
        && *op.status != DesignWireStatus::kCover)
      throw std::invalid_argument("Invalid status");
    if (op.delta && ((op.kind != Kind::kMoveWire && op.kind != Kind::kMoveVia) || op.at || !op.points.empty()))
      throw std::invalid_argument("Conflicting movement fields");
    if (op.kind == Kind::kAddWire || op.kind == Kind::kAddVia)
      return add(op);
    const auto id = target(op);
    auto shape = routing.shape(id);
    const auto wire = shape.wire;
    const auto net = routing.wire(wire).net;
    const auto status = routing.wire(wire).status;
    if (status == DesignWireStatus::kShield || status == DesignWireStatus::kNoShield
        || (op.kind != Kind::kSetStatus && status != DesignWireStatus::kRouted))
      throw std::invalid_argument("protected route shape");
    std::optional<DesignRouteShapeAttributes> attrs;
    if (const auto* extra = routing.shapeAttributes(id))
      attrs = *extra;
    const auto key = original.contains(id.packed()) ? original.at(id.packed()) : id;
    if (op.kind == Kind::kSetStatus) {
      if (!op.status)
        throw std::invalid_argument("Missing status");
      if (*op.status == status)
        return net;
      shape.wire = routing.createWire({.net = net, .status = *op.status});
      shape.source_path = UINT32_MAX;
      const auto replacement = routing.createShape(shape.wire, shape, attrs);
      erase(id, wire);
      current[key.packed()] = replacement;
      original[replacement.packed()] = key;
      if (auto it = changes.find(key.packed()); it != changes.end())
        it->second.after = replacement;
      return net;
    }

    auto [it, inserted] = changes.try_emplace(key.packed(), Change{net, {}, id});
    if (inserted)
      route_contacts::visit_metal(storage, physical, id, [&](auto metal) { it->second.before.push_back(metal); });
    if (op.kind == Kind::kRemoveWire || op.kind == Kind::kRemoveVia) {
      it->second.after = {};
      erase(id, wire);
    } else if (op.delta || op.kind == Kind::kMoveVia) {
      RouteTranslation move{.shape = id};
      if (op.delta) {
        move.dx = op.delta->x;
        move.dy = op.delta->y;
      } else {
        if (!op.at)
          throw std::invalid_argument("Missing via location");
        const auto origin = std::get<DesignRouteVia>(shape.geometry).origin.position;
        move.dx = int64_t{op.at->x} - origin.x;
        move.dy = int64_t{op.at->y} - origin.y;
      }
      routing.translateRoutes({&move, 1});
    } else {
      auto& segment = std::get<DesignRouteSegment>(shape.geometry);
      auto width = op.width;
      if (op.new_bbox) {
        if (!op.points.empty() || width)
          throw std::invalid_argument("new_bbox conflicts with new_width or new_points");
        width = fitBox(segment, *op.new_bbox, op.special);
      } else if (!op.points.empty()) {
        if (op.points.size() != 2)
          throw std::invalid_argument("Expected two points");
        segment.begin.position = op.points.front();
        segment.end.position = op.points.back();
      } else if (!width) {
        throw std::invalid_argument("Missing wire geometry");
      }
      checkPoints(segment.begin.position, segment.end.position);
      if (width) {
        if (!op.special && (op.width || *width != storage.segmentWidth(shape, attrs ? &*attrs : nullptr)))
          throw std::invalid_argument("regular_wire_custom_width_unsupported");
        checkWidth(physical, shape.layer, *width);
        if (op.special) {
          if (!attrs)
            attrs.emplace();
          attrs->width = *width;
          shape.flags |= DesignWirePathFlag::kHasWidth;
        }
      }
      routing.updateShape(id, shape, attrs);
      if (op.new_bbox && storage.shapeBoundingBox(id) != *op.new_bbox)
        throw std::invalid_argument("Unrepresentable new_bbox");
    }
    return net;
  }
};
}  // namespace
}  // namespace route_edit

std::vector<ShapeHandle> RouteEditService::shapes(bool special, std::string_view name) const
{
  const auto guard = _context.freezeReads();
  const auto& design = std::as_const(_context).design();
  const auto& nets = design.netlistStorage();
  const auto& storage = design.routingStorage();
  const auto net = special ? nets.findSpecialNet(name) : nets.findRegularNet(name);
  std::vector<ShapeHandle> result;
  if (net) {
    for (auto wire : storage.wireIds(net))
      storage.forEachShapeId(wire, [&](ShapeHandle id) {
        if (route_edit::editableKind(storage.shape(id)))
          result.push_back(id);
      });
  }
  return result;
}

RouteEditResult RouteEditService::apply(std::span<const RouteEditOperation> operations)
{
  const auto guard = _context.writeGuard();
  route_edit::Batch batch{_context};
  if (const auto id = batch.nets.findUnmodeledRouting()) {
    throw std::invalid_argument("cannot check edits against unmodeled DEF routing on net " + batch.nets.net(id).name);
  }
  RouteEditResult result;
  for (const auto& op : operations) {
    try {
      const auto net = batch.edit(op);
      (op.special ? result.modified_special_nets : result.modified_nets).insert(batch.nets.net(net).name);
      ++result.applied_count;
    } catch (const std::exception& e) {
      throw std::invalid_argument("ops[" + std::to_string(result.applied_count) + "]: " + e.what());
    }
  }
  route_edit::validate(batch.physical, batch.changes);
  return result;
}
}  // namespace eccdb

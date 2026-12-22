// SPDX-License-Identifier: MulanPSL-2.0
#include "DefFlattenEccdb.h"

#include <algorithm>
#include <array>
#include <tuple>
#include <utility>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

#include "DFConfig.hpp"
#include "design/DesignStore.h"
#include "adapters/common/PolygonRectDecomposer.h"
#include "io/def/DefDesignImporter.h"
#include "library/LibraryStore.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/context/DatabaseContext.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/instance/InstanceService.h"
#include "service/routing/RoutingService.h"
#include "tech/TechStore.h"

namespace eccdb::adapters {
namespace {

struct Transform
{
  int32_t xx = 1, xy = 0, yx = 0, yy = 1;
  int64_t x = 0, y = 0;

  Point point(Point input) const
  {
    const int64_t px = xx * int64_t{input.x} + xy * int64_t{input.y} + x;
    const int64_t py = yx * int64_t{input.x} + yy * int64_t{input.y} + y;
    if (!std::in_range<int32_t>(px) || !std::in_range<int32_t>(py)) {
      throw std::overflow_error("flatten_def geometry exceeds the DBU coordinate range");
    }
    return {static_cast<int32_t>(px), static_cast<int32_t>(py)};
  }

  Rect rectangle(Rect rect) const
  {
    const auto a = point({rect.ll_x, rect.ll_y});
    const auto b = point({rect.ur_x, rect.ur_y});
    return {std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)};
  }

  Transform compose(const Transform& inner) const
  {
    return {xx * inner.xx + xy * inner.yx, xx * inner.xy + xy * inner.yy,
            yx * inner.xx + yy * inner.yx, yx * inner.xy + yy * inner.yy,
            xx * inner.x + xy * inner.y + x, yx * inner.x + yy * inner.y + y};
  }

  DesignOrientation orient(DesignOrientation inner) const;
};

constexpr std::array kOrientations{
    Transform{1, 0, 0, 1}, Transform{-1, 0, 0, -1}, Transform{0, 1, -1, 0}, Transform{0, -1, 1, 0},
    Transform{-1, 0, 0, 1}, Transform{1, 0, 0, -1}, Transform{0, -1, -1, 0}, Transform{0, 1, 1, 0}};

DesignOrientation Transform::orient(DesignOrientation inner) const
{
  const auto combined = compose(kOrientations.at(static_cast<size_t>(inner)));
  const auto index = std::ranges::find_if(kOrientations, [&](const Transform& candidate) {
    return std::tie(combined.xx, combined.xy, combined.yx, combined.yy)
           == std::tie(candidate.xx, candidate.xy, candidate.yx, candidate.yy);
  });
  return static_cast<DesignOrientation>(index - kOrientations.begin());
}

Transform childTransform(const PhysicalDesignService& parent, DesignInstanceId id, Rect child_die)
{
  auto transform = kOrientations.at(static_cast<size_t>(parent.instance(id).orientation));
  const auto origin = parent.placeInstanceMasterPoint(id, {});
  transform.x = int64_t{origin.x} - transform.xx * int64_t{child_die.ll_x} - transform.xy * int64_t{child_die.ll_y};
  transform.y = int64_t{origin.y} - transform.yx * int64_t{child_die.ll_x} - transform.yy * int64_t{child_die.ll_y};
  return transform;
}

struct PackedIdHash
{
  size_t operator()(const auto& id) const noexcept { return std::hash<decltype(id.packed())>{}(id.packed()); }
};

template <typename Id, typename Value>
using IdMap = std::unordered_map<Id, Value, PackedIdHash>;

std::string uniqueName(const std::string& name, auto exists)
{
  std::string candidate = name;
  for (size_t suffix = 1; exists(candidate); ++suffix) {
    candidate = name + "_" + std::to_string(suffix);
  }
  return candidate;
}

class Flattener
{
 public:
  explicit Flattener(DatabaseContext& context)
      : _context(context), _target(context.design()), _tech(*context.technology()), _library(*context.library()),
        _connections(context), _instances(context), _routes(context)
  {
  }

  void run(const imj::DFConfig& config);

 private:
  using NetBindings = IdMap<DesignNetId, DesignNetId>;
  struct Scope
  {
    const DesignStore& design;
    std::string prefix;
    Transform transform;
    NetBindings nets;
    IdMap<DesignViaId, DesignViaId> vias;
    IdMap<DesignNonDefaultRuleId, DesignNonDefaultRuleId> rules;
    IdMap<DesignRegionId, DesignRegionId> regions;
    IdMap<DesignInstanceId, DesignInstanceId> instances;
  };

  void projectOccurrence(const PhysicalDesignService& parent, DesignInstanceId id, const Scope& scope);
  DesignNetId copyNet(Scope& scope, DesignNetId id, const DesignNet& net, bool special);
  void copyRoutes(Scope& scope, DesignNetId source, DesignNetId target, const PhysicalDesignService& physical);
  void copyBoundaryGeometry(Scope& scope, const PhysicalDesignService& physical);
  void copyRegions(Scope& scope);
  void copyBlockages(const Scope& scope);
  void copyLeaf(Scope& scope, DesignInstanceId id, const DesignInstance& source);
  DesignViaId copyVia(Scope& scope, DesignViaId id);
  DesignNonDefaultRuleId copyRule(Scope& scope, DesignNonDefaultRuleId id);
  DesignNetId canonicalNet(DesignNetId id) const;
  void bindNet(Scope& scope, DesignNetId source, DesignNetId target);
  void mergeAliases(Scope& top, const PhysicalDesignService& physical);
  bool isSpecial(DesignNetId id) const { return _target.netlistStorage().isSpecialNet(id); }

  template <typename Value>
  void addSpecialGeometry(DesignNetId net, Value value)
  {
    auto& record = _geometry.emplace_back(net, DesignNetShapeId{});
    record.second = _target.routingStorage().appendNetShape(net, std::move(value));
  }

  DatabaseContext& _context;
  DesignStore& _target;
  TechStore& _tech;
  LibraryStore& _library;
  ConnectivityService _connections;
  InstanceService _instances;
  RoutingService _routes;
  std::map<std::string, std::unique_ptr<DesignStore>, std::less<>> _children;
  std::map<std::string, DesignNetId, std::less<>> _pg;
  std::set<std::string> _ancestors;
  NetBindings _aliases;
  std::vector<DesignNetId> _alias_order;
  std::vector<DesignInstanceId> _created_instances;
  std::vector<DesignNetId> _created_nets;
  std::vector<DesignWireId> _created_wires;
  std::vector<DesignViaId> _created_vias;
  std::vector<DesignNonDefaultRuleId> _created_rules;
  std::vector<DesignRegionId> _created_regions;
  std::vector<DesignBlockageId> _created_blockages;
  std::vector<std::pair<DesignNetId, DesignNetShapeId>> _geometry;
};

void Flattener::run(const imj::DFConfig& config)
{
  const PhysicalDesignService physical(_context);
  if (_target.netlistStorage().findUnmodeledRouting())
    throw std::invalid_argument("flatten_def cannot preserve unmodeled top-level routing");
  for (const auto& path : config.get_hierarchy_def_path_list()) {
    auto child = std::make_unique<DesignStore>(_tech.techRegistry(), _library.libraryRegistry());
    DefDesignImporter(*child).import(path);
    if (child->netlistStorage().findUnmodeledRouting())
      throw std::invalid_argument("flatten_def cannot preserve unmodeled child routing");
    const PhysicalDesignService source(_tech, _library, *child);
    const auto& name = source.designInfo().name;
    const auto master = source.library().cellMasterStorage().findCellMaster(name);
    if (!master || source.databaseUnitsPerMicron() != physical.databaseUnitsPerMicron()) {
      throw std::invalid_argument("flatten_def requires matching LEF masters and DEF database units for " + name);
    }
    const auto die = source.dieBounds();
    const auto& cell = source.master(master);
    if (int64_t{die.ur_x} - die.ll_x != cell.width || int64_t{die.ur_y} - die.ll_y != cell.height) {
      throw std::invalid_argument("flatten_def child DIEAREA does not match master " + name);
    }
    if (!_children.emplace(name, std::move(child)).second) {
      throw std::invalid_argument("duplicate flatten_def source: " + name);
    }
  }
  for (const auto& group : config.get_pg_connect_list()) {
    const auto top = physical.design().netlistStorage().findSpecialNet(group.get_top_net_name());
    if (!top) throw std::invalid_argument("flatten_def top PG net does not exist: " + group.get_top_net_name());
    for (const auto& child : group.get_child_net_name_list()) {
      _pg.emplace(child, top);
    }
  }

  std::vector<DesignInstanceId> roots;
  Scope top{.design = _target};
  const auto add_top_net = [&](auto id, const auto&) { top.nets.emplace(id, id); };
  physical.forEachRegularNet(add_top_net);
  physical.forEachSpecialNet(add_top_net);
  physical.forEachDesignVia([&](auto id, const auto&) { top.vias.emplace(id, id); });
  physical.forEachInstance([&](auto id, const auto& instance, auto terms) {
    if (!_children.contains(physical.master(instance.master).name)) return;
    for (const auto term_id : terms) {
      const auto& term = physical.instanceTerm(term_id);
      if (term.net && (_target.netlistStorage().net(term.net).flags & DesignNetFlag::kMustJoin)) {
        throw std::invalid_argument("flatten_def cannot remove a MUSTJOIN endpoint");
      }
    }
    roots.push_back(id);
  });

  const auto lock = _context.writeGuard();
  try {
    for (const auto id : roots) projectOccurrence(physical, id, top);
    mergeAliases(top, physical);
  } catch (...) {
    for (const auto& [net, id] : _geometry) static_cast<void>(_routes.destroyNetShape(net, id));
    for (const auto id : _created_blockages) static_cast<void>(_target.constraintStorage().destroyBlockage(id));
    for (const auto id : _created_wires) static_cast<void>(_routes.destroyWire(id));
    for (const auto id : _created_nets) static_cast<void>(_connections.deleteNet(id));
    for (const auto id : _created_instances) static_cast<void>(_instances.destroy(id));
    for (const auto id : _created_regions) static_cast<void>(_target.constraintStorage().destroyRegion(id));
    for (const auto id : _created_rules) static_cast<void>(_target.routingStorage().destroyNonDefaultRule(id));
    for (const auto id : _created_vias) static_cast<void>(_routes.destroyVia(id));
    throw;
  }
  for (const auto id : _alias_order) static_cast<void>(_connections.deleteNet(id));
  for (const auto id : roots) static_cast<void>(_instances.destroy(id));
  _context.notifyAfter({.domains = DatabaseChangeDomain::kGeometry | DatabaseChangeDomain::kConstraints});
}

DesignNetId Flattener::canonicalNet(DesignNetId id) const
{
  for (auto parent = _aliases.find(id); parent != _aliases.end(); parent = _aliases.find(id)) {
    id = parent->second;
  }
  return id;
}

void Flattener::bindNet(Scope& scope, DesignNetId source, DesignNetId target)
{
  const auto [found, inserted] = scope.nets.emplace(source, target);
  if (inserted) return;
  const auto preferred = canonicalNet(found->second);
  const auto other = canonicalNet(target);
  if (preferred == other) return;
  const auto& netlist = _target.netlistStorage();
  if (isSpecial(preferred) != isSpecial(other)
      || ((netlist.net(preferred).flags | netlist.net(other).flags) & DesignNetFlag::kMustJoin)) {
    throw std::invalid_argument("flatten_def cannot merge incompatible parent nets");
  }
  _aliases.emplace(other, preferred);
  _alias_order.push_back(other);
}

void Flattener::mergeAliases(Scope& top, const PhysicalDesignService& physical)
{
  for (const auto id : _alias_order) {
    copyRoutes(top, id, canonicalNet(id), physical);
  }
  std::vector<std::pair<DesignInstanceTermId, DesignNetId>> moved_terms;
  std::vector<std::pair<DesignBlockTermId, DesignNetId>> moved_ports;
  try {
    for (const auto id : _alias_order) {
      const auto target = canonicalNet(id);
      std::vector<DesignInstanceTermId> terms;
      std::vector<DesignBlockTermId> ports;
      physical.forEachNetPin(id, {
          .instance_pin = [&](auto pin_id, const auto&, const auto&, const auto&) { terms.push_back(pin_id); },
          .io_pin = [&](auto pin_id, const auto&) { ports.push_back(pin_id); }});
      moved_terms.reserve(moved_terms.size() + terms.size());
      moved_ports.reserve(moved_ports.size() + ports.size());
      for (const auto pin : terms) {
        _connections.reconnect(pin, target);
        moved_terms.emplace_back(pin, id);
      }
      for (const auto pin : ports) {
        _connections.reconnect(pin, target);
        moved_ports.emplace_back(pin, id);
      }
    }
  } catch (...) {
    for (const auto& [pin, net] : moved_terms) _connections.reconnect(pin, net);
    for (const auto& [pin, net] : moved_ports) _connections.reconnect(pin, net);
    throw;
  }
}

void Flattener::projectOccurrence(const PhysicalDesignService& parent, DesignInstanceId id, const Scope& scope)
{
  const auto& instance = parent.instance(id);
  const auto& name = parent.master(instance.master).name;
  if (!_ancestors.insert(name).second) {
    throw std::invalid_argument("flatten_def hierarchy cycle through " + name);
  }
  const auto& child = *_children.at(name);
  const PhysicalDesignService source(_tech, _library, child);
  Scope current{.design = child, .prefix = scope.prefix + instance.name + "__",
                .transform = scope.transform.compose(childTransform(parent, id, source.dieBounds()))};
  for (const auto term_id : parent.instanceTerms(id)) {
    const auto& term = parent.instanceTerm(term_id);
    const auto& pin_name = parent.masterTerm(term.master_term).name;
    const auto port_id = source.design().netlistStorage().findBlockTerm(pin_name);
    if (!port_id) {
      if (term.net || term.special_net) throw std::invalid_argument("flatten_def missing connected child port " + name + "/" + pin_name);
      continue;
    }
    const auto& port = child.netlistStorage().blockTerm(port_id);
    const auto parent_net = term.special_net ? term.special_net : term.net;
    const auto child_net = port.special_net ? port.special_net : port.net;
    if (parent_net && child_net) bindNet(current, child_net, canonicalNet(scope.nets.at(parent_net)));
  }
  const auto copy_net = [&](bool special) {
    return [&, special](auto id, const auto& net) {
      const auto target = copyNet(current, id, net, special);
      copyRoutes(current, id, target, source);
    };
  };
  source.forEachRegularNet(copy_net(false));
  source.forEachSpecialNet(copy_net(true));
  copyBoundaryGeometry(current, source);
  copyRegions(current);
  source.forEachInstance([&](auto child_id, const auto& leaf, auto) {
    if (_children.contains(source.master(leaf.master).name)) {
      projectOccurrence(source, child_id, current);
    } else {
      copyLeaf(current, child_id, leaf);
    }
  });
  copyBlockages(current);
  _ancestors.erase(name);
}

DesignNetId Flattener::copyNet(Scope& scope, DesignNetId id, const DesignNet& input, bool special)
{
  if (const auto bound = scope.nets.find(id); bound != scope.nets.end()) return canonicalNet(bound->second);
  const auto global = _pg.find(input.name);
  if (global != _pg.end() && (special || input.use == DesignSignalUse::kPower || input.use == DesignSignalUse::kGround)) {
    scope.nets.emplace(id, global->second);
    return global->second;
  }
  auto net = input;
  if (net.design_non_default_rule) {
    net.design_non_default_rule = copyRule(scope, net.design_non_default_rule);
  }
  const auto& target = _target.netlistStorage();
  net.name = uniqueName(scope.prefix + net.name, [&](auto name) {
    return special ? target.findSpecialNet(name) : target.findRegularNet(name);
  });
  const auto output = _connections.createNet(std::move(net), special);
  _created_nets.push_back(output);
  scope.nets.emplace(id, output);
  return output;
}

DesignViaId Flattener::copyVia(Scope& scope, DesignViaId id)
{
  if (!id) return {};
  if (const auto found = scope.vias.find(id); found != scope.vias.end()) return found->second;
  const auto& source = scope.design.routingStorage().via(id);
  DesignVia via{.name = uniqueName(scope.prefix + source.name, [&](auto name) { return _routes.findVia(name); }),
                     .flags = source.flags, .pattern_name = source.pattern_name, .generated = source.generated};
  via.rectangles = source.rectangles;
  via.polygons = source.polygons;
  const auto target = _routes.createVia(std::move(via));
  _created_vias.push_back(target);
  scope.vias.emplace(id, target);
  return target;
}

DesignNonDefaultRuleId Flattener::copyRule(Scope& scope, DesignNonDefaultRuleId id)
{
  if (const auto found = scope.rules.find(id); found != scope.rules.end()) return found->second;
  auto rule = scope.design.routingStorage().nonDefaultRule(id);
  auto& routing = _target.routingStorage();
  rule.name = uniqueName(scope.prefix + rule.name, [&](auto name) { return routing.findNonDefaultRule(name); });
  for (auto& via : rule.vias) via.design_via = copyVia(scope, via.design_via);
  const auto target = routing.createNonDefaultRule(std::move(rule));
  _created_rules.push_back(target);
  scope.rules.emplace(id, target);
  return target;
}

void Flattener::copyRoutes(Scope& scope, DesignNetId source, DesignNetId target, const PhysicalDesignService& physical)
{
  const auto& geometry = scope.design.routingStorage();
  const auto& transform = scope.transform;
  geometry.forEachWire(source, [&](auto id, const auto& wire) {
    const auto shield = geometry.shieldNet(wire);
    auto& symbols = _target.designRegistry().symbols();
    const auto output = _routes.createWire({.net = target, .status = wire.status,
        .shield_net = shield.empty() ? SymbolId::kInvalid : symbols.intern(shield)});
    _created_wires.push_back(output);
    geometry.forEachShape(id, [&](auto, auto shape, const auto* attributes) {
      shape.wire = output;
      std::visit([&](auto& element) {
        using Shape = std::remove_cvref_t<decltype(element)>;
        if constexpr (std::is_same_v<Shape, DesignRouteSegment>) {
          element.begin.position = transform.point(element.begin.position);
          element.end.position = transform.point(element.end.position);
        } else if constexpr (std::is_same_v<Shape, DesignRoutePatch>) {
          element.anchor.position = transform.point(element.anchor.position);
          element.rectangle = transform.rectangle(element.rectangle);
        } else if constexpr (std::is_same_v<Shape, DesignRouteVia>) {
          element.origin.position = transform.point(element.origin.position);
          auto& via = element.via;
          via.design_via = copyVia(scope, via.design_via);
          via.orientation = transform.orient(via.orientation);
          const auto x = via.step_x;
          const auto y = via.step_y;
          via.step_x = transform.xx * x + transform.xy * y;
          via.step_y = transform.yx * x + transform.yy * y;
          if (transform.xx == 0) std::swap(via.rows, via.columns);
        } else {
          element.point.position = transform.point(element.point.position);
        }
      }, shape.geometry);
      static_cast<void>(_routes.createShape(output, std::move(shape), attributes ? std::optional{*attributes} : std::nullopt));
    });
  });
  physical.design().routingStorage().forEachNetGeometry(source, {
      .rectangle = [&](auto rect) {
        rect.rectangle = transform.rectangle(rect.rectangle);
        addSpecialGeometry(target, std::move(rect));
      },
      .polygon = [&](auto poly) {
        for (auto& p : poly.points) p = transform.point(p);
        addSpecialGeometry(target, std::move(poly));
      },
      .via = [&](auto via) {
        for (auto& p : via.origins) p = transform.point(p);
        via.design_via = copyVia(scope, via.design_via);
        via.orientation = transform.orient(via.orientation);
        addSpecialGeometry(target, std::move(via));
      }});
}

void Flattener::copyBoundaryGeometry(Scope& scope, const PhysicalDesignService& physical)
{
  physical.forEachBlockTerm([&](auto id, const auto& pin) {
    const auto input = pin.special_net ? pin.special_net : pin.net;
    if (!input) return;
    const auto net = canonicalNet(scope.nets.at(input));
    const bool special = isSpecial(net);
    DesignWireId wire;
    const auto append_route = [&](DesignRouteShape shape, std::optional<DesignRouteShapeAttributes> attributes = std::nullopt) {
      if (!wire) {
        wire = _routes.createWire({.net = net});
        _created_wires.push_back(wire);
      }
      shape.wire = wire;
      static_cast<void>(_routes.createShape(wire, std::move(shape), std::move(attributes)));
    };
    const auto append_rectangle = [&](TechRoutingLayerId layer, Rect input, uint32_t flags, uint32_t mask) {
      const auto rect = scope.transform.rectangle(input);
      const bool has_mask = (flags & DesignPinShapeFlag::kHasMask) != 0;
      if (special) {
        addSpecialGeometry(net, DesignNetRectangle{.layer = layer, .rectangle = rect,
            .flags = has_mask ? DesignNetGeometryFlag::kHasMask : 0u, .mask = mask});
        return;
      }
      append_route({.layer = layer, .flags = has_mask ? DesignWirePathFlag::kHasMask : 0u,
          .geometry = DesignRoutePatch{.anchor = {.position = {rect.ll_x, rect.ll_y}}, .rectangle = rect}},
          has_mask ? std::optional{DesignRouteShapeAttributes{.mask = mask}} : std::nullopt);
    };
    physical.forEachIoPinGeometry(id, {
        .rectangle = [&](const auto& shape) {
          if (physical.layerKind(shape.layer) == GeometryLayerKind::kRouting) {
            append_rectangle(TechRoutingLayerId{shape.layer.entity()}, shape.rectangle, shape.flags, shape.mask);
          }
        },
        .polygon = [&](const auto& shape) {
          if (physical.layerKind(shape.layer) != GeometryLayerKind::kRouting) return;
          const TechRoutingLayerId layer{shape.layer.entity()};
          if (special) {
            DesignNetPolygon polygon{.layer = layer,
                .flags = shape.flags & DesignPinShapeFlag::kHasMask ? DesignNetGeometryFlag::kHasMask : 0u, .mask = shape.mask};
            for (const auto point : shape.points) polygon.points.push_back(scope.transform.point(point));
            addSpecialGeometry(net, std::move(polygon));
          } else {
            for (const auto rect : decomposePolygonToRectangles(shape.points)) append_rectangle(layer, rect, shape.flags, shape.mask);
          }
        },
        .via = [&](const auto& shape) {
          const auto origin = scope.transform.point(shape.origin);
          const auto orientation = scope.transform.orient(shape.orientation);
          const auto via = copyVia(scope, shape.design_via);
          const bool has_mask = (shape.flags & DesignPinViaFlag::kHasMask) != 0;
          if (special) {
            addSpecialGeometry(net, DesignNetVia{.tech_via = shape.tech_via, .design_via = via, .origins = {origin},
                .orientation = orientation, .flags = has_mask ? DesignNetGeometryFlag::kHasMask : 0u,
                .top_mask = shape.top_mask, .cut_mask = shape.cut_mask, .bottom_mask = shape.bottom_mask});
          } else {
            const auto layers = physical.routingViaLayers(shape.tech_via, shape.design_via);
            if (layers.bottom && layers.top) {
              append_route({.layer = layers.bottom, .geometry = DesignRouteVia{.origin = {.position = origin},
                  .via = {.tech_via = shape.tech_via, .design_via = via, .orientation = orientation,
                      .flags = has_mask ? DesignWireViaFlag::kHasMask : 0u,
                      .top_mask = shape.top_mask, .cut_mask = shape.cut_mask, .bottom_mask = shape.bottom_mask},
                  .exit_layer = layers.top}});
            }
          }
        }});
  });
}

void Flattener::copyRegions(Scope& scope)
{
  const auto& source = scope.design.constraintStorage();
  auto& result = _target.constraintStorage();
  for (const auto id : source.regions()) {
    const auto& value = source.region(id);
    DesignRegion region{.name = uniqueName(scope.prefix + value.name, [&](auto name) { return result.findRegion(name); }),
                              .type = value.type};
    for (const auto rectangle : value.rectangles) region.rectangles.push_back(scope.transform.rectangle(rectangle));
    const auto target = result.createRegion(std::move(region));
    _created_regions.push_back(target);
    scope.regions.emplace(id, target);
  }
}

void Flattener::copyBlockages(const Scope& scope)
{
  const auto& source = scope.design.constraintStorage();
  for (const auto id : source.blockages()) {
    const auto& value = source.blockage(id);
    DesignBlockage blockage{.kind = value.kind, .flags = value.flags, .layer = value.layer, .partial = value.partial,
                                  .spacing = value.spacing, .design_rule_width = value.design_rule_width, .mask = value.mask};
    if (value.component) {
      const auto leaf = scope.instances.find(value.component);
      if (leaf != scope.instances.end()) blockage.component = leaf->second;
      else blockage.flags &= ~DesignBlockageFlag::kHasComponent;
    }
    for (const auto rectangle : value.geometry.rects) blockage.geometry.rects.push_back(scope.transform.rectangle(rectangle));
    for (const auto& polygon : value.geometry.polygons) {
      auto& points = blockage.geometry.polygons.emplace_back().points;
      points.reserve(polygon.size());
      for (const auto point : polygon) points.push_back(scope.transform.point(point));
    }
    _created_blockages.push_back(_target.constraintStorage().createBlockage(std::move(blockage)));
  }
}

void Flattener::copyLeaf(Scope& scope, DesignInstanceId id, const DesignInstance& source)
{
  auto value = source;
  value.name = uniqueName(scope.prefix + source.name, [&](auto name) { return _target.netlistStorage().findInstance(name); });
  const auto& master = _library.cellMasterStorage().cellMaster(source.master);
  const bool rotated = isQuarterTurnOrientation(source.orientation);
  const auto width = static_cast<int32_t>(rotated ? master.height : master.width);
  const auto height = static_cast<int32_t>(rotated ? master.width : master.height);
  const auto bounds_in_scope = scope.transform.rectangle(
      {source.origin.x, source.origin.y, source.origin.x + width, source.origin.y + height});
  value.origin = {bounds_in_scope.ll_x, bounds_in_scope.ll_y};
  value.orientation = scope.transform.orient(source.orientation);
  if (value.region) value.region = scope.regions.at(value.region);
  std::vector<Rect> bounds;
  bounds.reserve(value.region_bounds.size());
  for (const auto rectangle : value.region_bounds) {
    bounds.push_back(scope.transform.rectangle(rectangle));
  }
  value.region_bounds.clear();
  const auto output = _instances.create(std::move(value), bounds);
  _created_instances.push_back(output);
  scope.instances.emplace(id, output);
  const auto& input = scope.design.netlistStorage();
  const auto& target = _target.netlistStorage();
  for (const auto term_id : input.instanceTerms(id)) {
    const auto& term = input.instanceTerm(term_id);
    const auto output_term = target.findInstanceTerm(output, term.master_term);
    if (term.net) _connections.connect(output_term, canonicalNet(scope.nets.at(term.net)));
    if (term.special_net) _connections.connect(output_term, canonicalNet(scope.nets.at(term.special_net)));
  }
}

}  // namespace

void flattenMjDef(DatabaseContext& context, imj::MJConfigMap& config)
{
  if (!context.technology() || !context.library()) {
    throw std::invalid_argument("flatten_def requires EccDB technology and library");
  }
  imj::DFConfig options;
  if (!imj::readFlattenDefConfig(options, config)) {
    throw std::invalid_argument("invalid flatten_def configuration");
  }
  Flattener(context).run(options);
}
}  // namespace eccdb::adapters

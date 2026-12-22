// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include "LVSInterfaceEccdb.h"

#include "LVSInterface.hpp"

#include <algorithm>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "ConnectType.hpp"
#include "DataManager.hpp"
#include "DefData.hpp"
#include "Die.hpp"
#include "Logger.hpp"
#include "Net.hpp"
#include "NetlistData.hpp"
#include "RoutingShape.hpp"
#include "Shape.hpp"
#include "adapters/common/PolygonRectDecomposer.h"
#include "io/verilog/VerilogSignalName.h"
#include "service/context/DatabaseContext.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/geometry/RouteViaArray.h"
#include "storage/design/DesignStore.h"
#include "storage/library/LibraryStore.h"
#include "storage/library/cell_master/model/CellMasterComponents.h"
#include "storage/library/site/model/SiteComponents.h"
#include "storage/tech/TechStore.h"

namespace ilvs::detail {
namespace {

[[nodiscard]] std::string ioTerminalName(const std::string& name)
{
  return "PIN/" + name;
}

// EccDB intentionally retains a DEF identifier exactly as it appeared on
// input so a later DEF export can round-trip it.  iLVS, however, compares
// that physical name with the reference Verilog identifier.  Decode only
// paired DEF escape markers at this boundary: a doubled slash represents one
// literal slash, while an unmatched slash remains visible instead of being
// silently discarded.
[[nodiscard]] std::string lvsNetName(std::string_view name)
{
  std::string result;
  result.reserve(name.size());
  for (std::size_t index = 0; index < name.size(); ++index) {
    if (name[index] == '\\' && index + 1u < name.size()) {
      ++index;
    }
    result.push_back(name[index]);
  }
  return result;
}

// Restore only a port collision rename made by the Verilog exporter. Exact
// reference names win, and iLVS still compares every terminal on both nets.
void restoreExportedWireName(NetlistData& reference, const eccdb::DesignNetlistStorage& netlist, eccdb::DesignNetId id,
                             const std::string& name, const std::string& physical)
{
  auto& logical = reference.get_net_map();
  if (logical.contains(physical)) return;
  const auto port = netlist.findBlockTerm(name);
  if (!port || netlist.blockTerm(port).net == id) return;

  const auto wire = eccdb::verilog_detail::internalWireName(netlist, name);
  auto node = logical.extract(wire);
  if (node.empty()) return;
  node.key() = physical;
  logical.insert(std::move(node));
  auto& aliases = reference.get_net_alias_map();
  if (auto entry = aliases.extract(wire); !entry.empty()) {
    entry.key() = physical;
    aliases.insert(std::move(entry));
  }
}

void registerLvsNetName(std::unordered_map<std::string, std::string>& physical_names, std::string_view physical_name,
                        const std::string& lvs_name)
{
  const auto [found, inserted] = physical_names.try_emplace(lvs_name, physical_name);
  if (!inserted && found->second != physical_name) {
    throw std::runtime_error("iLVS cannot compare DEF nets '" + found->second + "' and '" + std::string(physical_name)
                             + "': both decode to '" + lvs_name + "'");
  }
}

[[nodiscard]] std::string instanceTerminalName(const eccdb::DesignInstance& instance, const eccdb::LibraryMasterTerm& term)
{
  return instance.name + "/" + term.name;
}

[[nodiscard]] bool isPad(eccdb::LibraryCellMasterType type)
{
  return type >= eccdb::LibraryCellMasterType::kPad && type <= eccdb::LibraryCellMasterType::kPadAreaIo;
}

[[nodiscard]] bool isIoSupplyMaster(const eccdb::PhysicalDesignService& physical, const eccdb::LibraryCellMaster& master)
{
  if (isPad(master.type)) return true;
  if (master.type < eccdb::LibraryCellMasterType::kEndcap || !master.site) return false;
  return physical.site(*master.site).site_class == eccdb::LibrarySiteClass::kPad;
}

[[nodiscard]] ConnectType supplyType(eccdb::DesignSignalUse use)
{
  if (use == eccdb::DesignSignalUse::kPower) return ConnectType::kPower;
  if (use == eccdb::DesignSignalUse::kGround) return ConnectType::kGround;
  return ConnectType::kNone;
}

[[nodiscard]] bool isConstantSupply(const eccdb::DesignNet& net)
{
  // Reserved by the Verilog import plan. These are logic values, not physical rails.
  return (net.name == "__ecc_verilog_constant_0" && net.use == eccdb::DesignSignalUse::kGround)
         || (net.name == "__ecc_verilog_constant_1" && net.use == eccdb::DesignSignalUse::kPower);
}

class SupplyClassifier
{
 public:
  SupplyClassifier(const eccdb::DesignNetlistStorage& nets, const eccdb::LibraryStore& library) : _nets(nets), _library(library)
  {
    _nets.forEachSpecialNet([&](const auto, const auto& net) {
      if (supplyType(net.use) != ConnectType::kNone) _has_rails = true;
    });
  }

  [[nodiscard]] ConnectType classify(eccdb::DesignNetId id, const eccdb::DesignNet& net, bool special) const
  {
    using Use = eccdb::DesignSignalUse;
    const auto explicit_type = supplyType(net.use);
    if (explicit_type != ConnectType::kNone) return explicit_type;

    // DEF may split the terminals and USE of one net between NETS and SPECIALNETS.
    const auto other = special ? _nets.findRegularNet(net.name) : _nets.findSpecialNet(net.name);
    const auto other_use = other ? _nets.net(other).use : Use::kNone;
    if (supplyType(other_use) != ConnectType::kNone) return supplyType(other_use);
    const bool has_special_section = special || other;
    if (has_special_section && (net.use != Use::kNone || other_use != Use::kNone)) return ConnectType::kNone;
    if (net.use != Use::kSignal && net.use != Use::kNone) return ConnectType::kNone;

    // Only a consistent set of supply terminals can infer an omitted role.
    // Verilog IOs often have no supply type, but must be backed by a cell PG pin.
    const bool allow_untyped_io = !_has_rails && !has_special_section;
    bool has_power = false;
    bool has_ground = false;
    bool has_instance_pg = false;
    bool has_untyped_io = false;
    const auto inspect = [&](eccdb::DesignNetId owner) {
      auto terms = _nets.instanceTerms(owner);
      std::vector<eccdb::DesignInstanceTermId> resolved;
      if (_nets.specialNetWildcard(owner)) {
        resolved = _nets.resolvedInstanceTerms(owner);
        terms = resolved;
      }
      for (auto pin_id : terms) {
        const auto term = _nets.instanceTerm(pin_id).master_term;
        if (!_library.masterTermStorage().contains(term)) return false;
        const auto use = _library.masterTermStorage().masterTerm(term).use;
        if (use == eccdb::LibraryMasterTermUse::kPower) {
          has_power = true;
        } else if (use == eccdb::LibraryMasterTermUse::kGround) {
          has_ground = true;
        } else {
          return false;
        }
        has_instance_pg = true;
      }
      for (auto pin_id : _nets.blockTerms(owner)) {
        const auto use = _nets.blockTerm(pin_id).use;
        if (use == Use::kPower) {
          has_power = true;
        } else if (use == Use::kGround) {
          has_ground = true;
        } else if (allow_untyped_io && (use == Use::kNone || use == Use::kSignal)) {
          has_untyped_io = true;
        } else {
          return false;
        }
      }
      return true;
    };
    if (!inspect(id) || (other && !inspect(other)) || (has_untyped_io && !has_instance_pg) || has_power == has_ground) {
      return ConnectType::kNone;
    }
    return has_power ? ConnectType::kPower : ConnectType::kGround;
  }

 private:
  const eccdb::DesignNetlistStorage& _nets;
  const eccdb::LibraryStore& _library;
  bool _has_rails = false;
};

void appendEntities(DesignData& data, const eccdb::DesignNetlistStorage& netlist, const eccdb::LibraryStore& library)
{
  netlist.forEachInstance([&](const auto, const auto& instance, const auto) {
    data.get_instance_name_set().insert(instance.name);
    if (instance.master && library.cellMasterStorage().contains(instance.master)) {
      const auto& master = library.cellMasterStorage().cellMaster(instance.master);
      if (!master.name.empty()) data.get_instance_master_map()[instance.name] = master.name;
    }
  });
  netlist.forEachBlockTerm([&](const auto, const auto& pin) {
    const auto name = ioTerminalName(pin.name);
    data.get_io_terminal_name_list().push_back(name);
    if (const auto type = supplyType(pin.use); type != ConnectType::kNone) {
      data.get_terminal_connect_type_map()[name] = type;
    }
  });
}

[[nodiscard]] bool isDriver(const eccdb::LibraryMasterTermDirection direction)
{
  return direction == eccdb::LibraryMasterTermDirection::kOutput || direction == eccdb::LibraryMasterTermDirection::kOutputTriState;
}

[[nodiscard]] eccdb::Rect polygonBounds(const std::span<const eccdb::Point> points)
{
  if (points.empty()) {
    return {};
  }
  return eccdb::pointBounds(points);
}

[[nodiscard]] RoutingShape toRoutingShape(const eccdb::PhysicalDesignService& physical, const eccdb::TechLayerId layer,
                                           const eccdb::Rect rectangle)
{
  const auto routing_layer = eccdb::TechRoutingLayerId{layer.entity()};
  RoutingShape result;
  Shape shape;
  shape.set_layer_idx(static_cast<int32_t>(layer.packed()));
  shape.set_ll_x(rectangle.ll_x);
  shape.set_ll_y(rectangle.ll_y);
  shape.set_ur_x(rectangle.ur_x);
  shape.set_ur_y(rectangle.ur_y);
  result.set_shape(shape);
  result.set_layer_order(static_cast<int32_t>(physical.routingLevel(routing_layer).value_or(0)));
  return result;
}

int32_t appendRoutingShape(NetRoutingGraph& routing, RoutingShape shape)
{
  auto& shapes = routing.get_routing_shape_list();
  shapes.push_back(std::move(shape));
  return static_cast<int32_t>(shapes.size()) - 1;
}

void appendVia(NetRoutingGraph& routing, const eccdb::PhysicalDesignService& physical, const eccdb::PhysicalViaPlacement& placement)
{
  const auto layers = physical.routingViaLayers(placement.tech_via, placement.design_via);
  std::optional<eccdb::Rect> bottom;
  std::optional<eccdb::Rect> top;
  const auto merge = [](std::optional<eccdb::Rect>& target, const eccdb::Rect rectangle) {
    target = target ? target->united(rectangle) : rectangle;
  };
  const auto visitor = eccdb::PhysicalGeometryVisitor{
      .rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
        if (rectangle.layer.entity() == layers.bottom.entity()) {
          merge(bottom, rectangle.rectangle);
        } else if (rectangle.layer.entity() == layers.top.entity()) {
          merge(top, rectangle.rectangle);
        }
      },
      .polygon = [&](const eccdb::PhysicalLayerPolygon& polygon) {
        const auto rectangle = polygonBounds(polygon.points);
        if (polygon.layer.entity() == layers.bottom.entity()) {
          merge(bottom, rectangle);
        } else if (polygon.layer.entity() == layers.top.entity()) {
          merge(top, rectangle);
        }
      }};
  if (placement.tech_via) {
    physical.forEachTechViaGeometry(placement.tech_via, placement.origin, placement.orientation, visitor);
  } else if (placement.design_via) {
    physical.forEachDesignViaGeometry(placement.design_via, placement.origin, placement.orientation, visitor);
  }
  if (!bottom || !top) {
    return;
  }
  const int32_t bottom_shape_idx = appendRoutingShape(
      routing, toRoutingShape(physical, eccdb::TechLayerId{layers.bottom.entity()}, *bottom));
  const int32_t top_shape_idx = appendRoutingShape(routing, toRoutingShape(physical, eccdb::TechLayerId{layers.top.entity()}, *top));
  routing.get_via_shape_idx_pair_list().emplace_back(bottom_shape_idx, top_shape_idx);
}

void appendRouteShape(NetRoutingGraph& routing, const eccdb::PhysicalDesignService& physical,
                      const eccdb::DesignRouteShapeId shape_id, const eccdb::DesignRouteShape& shape)
{
  std::visit(
      [&](const auto& geometry) {
        using Geometry = std::remove_cvref_t<decltype(geometry)>;
        if constexpr (std::is_same_v<Geometry, eccdb::DesignRouteSegment>) {
          // iLVS consumes rectangles. A diagonal's broad-phase BBox is not
          // its conductor and must not silently create electrical shorts.
          if (geometry.begin.position.x != geometry.end.position.x && geometry.begin.position.y != geometry.end.position.y) {
            throw std::invalid_argument("native iLVS requires Manhattan route segments");
          }
          appendRoutingShape(routing, toRoutingShape(physical, eccdb::TechLayerId{shape.layer.entity()},
                                                     physical.design().routingStorage().shapeBoundingBox(shape_id)));
        } else if constexpr (std::is_same_v<Geometry, eccdb::DesignRoutePatch>) {
          appendRoutingShape(routing, toRoutingShape(physical, eccdb::TechLayerId{shape.layer.entity()}, geometry.rectangle));
        } else if constexpr (std::is_same_v<Geometry, eccdb::DesignRouteVia>) {
          eccdb::forEachRouteViaPlacement(geometry, [&](const auto& via) { appendVia(routing, physical, via); });
        }
      },
      shape.geometry);
}

template <typename Visit, typename Emit>
void forEachRoutingBox(const eccdb::PhysicalDesignService& physical, const Visit& visit, const Emit& emit)
{
  const auto append = [&](eccdb::TechLayerId layer, eccdb::Rect bounds) {
    if (physical.layerKind(layer) == eccdb::GeometryLayerKind::kRouting) {
      emit(layer, bounds);
    }
  };
  const eccdb::PhysicalGeometryVisitor shapes{
      .rectangle = [&](const auto& rect) { append(rect.layer, rect.rectangle); },
      .polygon = [&](const auto& polygon) {
        // The iDB LEF reader decomposes PIN/OBS polygons before iLVS sees them.
        if (physical.layerKind(polygon.layer) != eccdb::GeometryLayerKind::kRouting) return;
        for (const auto box : eccdb::decomposePolygonToRectangles(polygon.points)) emit(polygon.layer, box);
      }};
  auto pin_shapes = shapes;
  pin_shapes.via = [&](const auto& via) { eccdb::visitViaPlacement(physical, via, shapes); };
  visit(pin_shapes);
}

void appendPinGeometry(std::vector<RoutingShape>& target, const eccdb::PhysicalDesignService& physical,
                       const std::function<void(const eccdb::PhysicalGeometryVisitor&)>& visit)
{
  forEachRoutingBox(physical, visit, [&](auto layer, auto box) { target.push_back(toRoutingShape(physical, layer, box)); });
}

bool isSupplyTerm(const eccdb::LibraryMasterTerm& term)
{
  return term.use == eccdb::LibraryMasterTermUse::kPower || term.use == eccdb::LibraryMasterTermUse::kGround;
}

bool isExternalPadSignalPin(const eccdb::PhysicalDesignService& physical, const eccdb::LibraryMasterTerm& term)
{
  if (isSupplyTerm(term)) return false;
  const auto& ports = physical.library().masterPortStorage();
  bool has_core = false;
  bool has_unclassified = false;
  for (const auto port : term.ports) {
    const auto kind = ports.masterPort(port).port_class;
    if (kind == eccdb::LibraryMasterPortClass::kBump) return true;
    if (kind == eccdb::LibraryMasterPortClass::kCore) {
      has_core = true;
    } else {
      has_unclassified = true;
    }
  }
  if (has_core && !has_unclassified) return false;

  // For unclassified PADs, only the highest signal metal can stand in for a portless IO.
  const auto top_layer = [&](const eccdb::LibraryMasterTerm& pin) {
    int32_t order = -1;
    const auto inspect = [&](const auto& shape) {
      if (physical.layerKind(shape.layer) == eccdb::GeometryLayerKind::kRouting) {
        const auto layer = eccdb::TechRoutingLayerId{shape.layer.entity()};
        order = std::max(order, static_cast<int32_t>(physical.routingLevel(layer).value_or(0)));
      }
    };
    for (const auto port : pin.ports) {
      physical.forEachMasterPinGeometry(port, {.rectangle = inspect, .polygon = inspect});
    }
    return order;
  };
  const int32_t pin_order = top_layer(term);
  if (pin_order < 0) return false;
  for (const auto id : physical.library().masterTermStorage().masterTerms(term.master)) {
    const auto& candidate = physical.masterTerm(id);
    if (!isSupplyTerm(candidate) && top_layer(candidate) > pin_order) return false;
  }
  return true;
}

std::vector<eccdb::Rect> subtractPins(eccdb::Rect box, const std::vector<eccdb::Rect>& cuts)
{
  std::vector<eccdb::Rect> pieces;
  if (box.hasArea()) pieces.push_back(box);
  std::vector<eccdb::Rect> next;
  for (const auto cut : cuts) {
    if (pieces.empty()) break;
    if (!cut.hasArea()) continue;
    next.clear();
    for (const auto part : pieces) {
      const int32_t x0 = std::max(part.ll_x, cut.ll_x), y0 = std::max(part.ll_y, cut.ll_y);
      const int32_t x1 = std::min(part.ur_x, cut.ur_x), y1 = std::min(part.ur_y, cut.ur_y);
      if (x0 >= x1 || y0 >= y1) {
        next.push_back(part);
        continue;
      }
      if (part.ll_x < x0) next.push_back({part.ll_x, part.ll_y, x0, part.ur_y});
      if (x1 < part.ur_x) next.push_back({x1, part.ll_y, part.ur_x, part.ur_y});
      if (part.ll_y < y0) next.push_back({x0, part.ll_y, x1, y0});
      if (y1 < part.ur_y) next.push_back({x0, y1, x1, part.ur_y});
    }
    pieces.swap(next);
  }
  return pieces;
}

struct MasterObstacle
{
  eccdb::TechLayerId layer;
  eccdb::Rect box;
};

std::vector<MasterObstacle> masterObstacles(const eccdb::PhysicalDesignService& physical, eccdb::LibraryCellMasterId master)
{
  // LEF OBS can cover legal pin access, including via enclosures. Remove these
  // rectangles in master coordinates once, before transforming each occurrence.
  std::unordered_map<uint32_t, std::vector<eccdb::Rect>> cuts;
  forEachRoutingBox(physical, [&](const auto& visitor) {
    for (const auto term : physical.library().masterTermStorage().masterTerms(master)) {
      for (const auto port : physical.masterPorts(term)) physical.forEachMasterPinGeometry(port, visitor);
    }
  }, [&](auto layer, auto box) { cuts[layer.packed()].push_back(box.normalized()); });
  std::vector<MasterObstacle> result;
  forEachRoutingBox(physical, [&](const auto& visitor) { physical.forEachMasterObstructionGeometry(master, visitor); },
                    [&](auto layer, auto box) {
                      for (auto piece : subtractPins(box.normalized(), cuts[layer.packed()])) result.push_back({layer, piece});
                    });
  return result;
}

void appendObstacles(DefData& def_data, const eccdb::PhysicalDesignService& physical)
{
  auto& graph = def_data.get_physical_graph();
  std::unordered_map<uint32_t, std::vector<MasterObstacle>> cache;
  physical.forEachInstance([&](auto id, const auto& instance, auto terms) {
    if (!physical.isPlaced(id)) return;
    int32_t owner = -1;
    const auto add = [&](auto layer, eccdb::Rect box) {
      if (owner < 0) owner = graph.getOrCreateObsInstanceId(instance.name);
      graph.addObstacleShape(toRoutingShape(physical, layer, box).get_shape(), owner);
    };
    if (physical.library().cellMasterStorage().hasObs(instance.master)) {
      auto [entry, inserted] = cache.try_emplace(instance.master.packed());
      if (inserted) entry->second = masterObstacles(physical, instance.master);
      for (const auto& [layer, box] : entry->second) {
        const auto a = physical.placeInstanceMasterPoint(id, {box.ll_x, box.ll_y});
        const auto b = physical.placeInstanceMasterPoint(id, {box.ur_x, box.ur_y});
        add(layer, eccdb::Rect{a.x, a.y, b.x, b.y}.normalized());
      }
    }
    // A floating signal pin is an obstacle in its own right. The placed-pin
    // visitor already includes the instance transform and via orientation.
    for (const auto pin_id : terms) {
      const auto& pin = physical.instanceTerm(pin_id);
      if (pin.net || pin.special_net || isSupplyTerm(physical.masterTerm(pin.master_term))) continue;
      forEachRoutingBox(physical, [&](const auto& visitor) { physical.forEachPlacedInstancePinGeometry(pin_id, visitor); }, add);
    }
  });
}

bool isSubstrateOnly(const eccdb::PhysicalDesignService& physical,
                     const std::function<void(const eccdb::PhysicalGeometryVisitor&)>& visit)
{
  bool saw_shape = false;
  bool substrate_only = true;
  const auto inspect = [&](eccdb::TechLayerId layer) {
    saw_shape = true;
    substrate_only &= physical.isMastersliceLayer(layer)
                      || physical.tech().implantLayerStorage().contains(eccdb::TechImplantLayerId{layer.entity()});
  };
  visit({.rectangle = [&](const auto& shape) { inspect(shape.layer); },
         .polygon = [&](const auto& shape) { inspect(shape.layer); },
         .via = [&](const auto&) { substrate_only = false; }});
  return saw_shape && substrate_only;
}

void appendNetPins(DefData& def_data, const eccdb::PhysicalDesignService& physical, const eccdb::DesignNetId net_id,
                   const std::string& net_name, ConnectType type)
{
  auto& routing = def_data.get_physical_graph().getOrCreateNetRoutingGraph(net_name);
  auto& physical_graph = def_data.get_physical_graph();
  const auto& nets = physical.design().netlistStorage();
  const auto& net = nets.net(net_id);
  const bool signal = type == ConnectType::kNone;
  const bool power = type == ConnectType::kPower && !isConstantSupply(net);
  const bool ground = type == ConnectType::kGround && !isConstantSupply(net);
  if (power) {
    physical_graph.get_power_net_name_set().insert(net_name);
  } else if (ground) {
    physical_graph.get_ground_net_name_set().insert(net_name);
  }
  if (signal) {
    const bool unmodeled = (net.flags & eccdb::DesignNetFlag::kUnmodeledRouting) != 0u;
    if (unmodeled) routing.set_has_unmodeled_routing(true);
    // A wildcard selector still declares connectivity even if no instance
    // matches. Only pinless, fully modeled decorations omit the entity.
    if (!nets.isSpecialNet(net_id) || unmodeled || nets.specialNetWildcard(net_id)) {
      def_data.get_net_map().try_emplace(net_name);
    }
  }
  // Keep the physical rail spelling, but compare DEF identifiers to Verilog names.
  const auto binding_name = power || ground ? lvsNetName(net.name) : std::string{};
  if (power || ground) def_data.get_pg_net_name_set().insert(binding_name);
  const auto record_terminal = [&](const std::string& terminal_name) {
    if (power || ground) {
      def_data.get_terminal_connect_type_map()[terminal_name] = type;
      def_data.get_pg_terminal_net_map()[terminal_name] = binding_name;
    } else if (signal) {
      def_data.get_net_map()[net_name].get_terminal_name_list().push_back(terminal_name);
    }
  };
  std::optional<std::string> input_io_driver;
  std::optional<std::string> pad_terminal;
  bool share_pad_shapes = false;
  physical.forEachNetPin(
      net_id,
      {.instance_pin = [&](const auto pin_id, const auto& instance_pin, const auto& instance, const auto& term) {
         const std::string terminal_name = instanceTerminalName(instance, term);
         record_terminal(terminal_name);
         const bool placed = physical.isPlaced(instance_pin.instance);
         const auto visit = [&](const eccdb::PhysicalGeometryVisitor& visitor) {
           physical.forEachPlacedInstancePinGeometry(pin_id, visitor);
         };
         if ((power || ground) && placed && isSubstrateOnly(physical, visit)) {
           physical_graph.get_non_routing_supply_pin_net_map()[terminal_name] = net_name;
           return;
         }
         if (power) {
           physical_graph.get_power_instance_pin_net_map()[terminal_name] = net_name;
         } else if (ground) {
           physical_graph.get_ground_instance_pin_net_map()[terminal_name] = net_name;
         }
         const auto& master = physical.master(instance.master);
         if ((power || ground) && isIoSupplyMaster(physical, master)) {
           physical_graph.get_io_supply_terminal_set().insert(terminal_name);
         }
         if (signal && isDriver(term.direction) && routing.get_driver_terminal_name().empty()) {
           routing.set_driver_terminal_name(terminal_name);
         }
         if (!placed) return;
         std::vector<RoutingShape> shapes;
         appendPinGeometry(shapes, physical, visit);
         if (!shapes.empty()) {
           auto& shape_indices = routing.get_terminal_shape_idx_map()[terminal_name];
           shape_indices.reserve(shape_indices.size() + shapes.size());
           for (auto& shape : shapes) {
             shape_indices.push_back(appendRoutingShape(routing, std::move(shape)));
           }
           if (signal && isPad(master.type)) {
             pad_terminal = terminal_name;
             share_pad_shapes = nets.instanceTerms(net_id).size() == 1 && nets.blockTerms(net_id).size() == 1
                                && isExternalPadSignalPin(physical, term);
           }
         }
       },
       .io_pin = [&](const auto pin_id, const auto& pin) {
         const std::string terminal_name = ioTerminalName(pin.name);
         record_terminal(terminal_name);
         // A top-level input is the source when a regular net has no cell output.
         // Defer assignment until all instance terms have had priority.
         if (signal && pin.direction == eccdb::DesignBlockTermDirection::kInput && !input_io_driver.has_value()) {
           input_io_driver = terminal_name;
         }
         std::vector<RoutingShape> shapes;
         appendPinGeometry(shapes, physical, [&](const eccdb::PhysicalGeometryVisitor& visitor) { physical.forEachIoPinGeometry(pin_id, visitor); });
         // Only a genuinely portless IO can share its unique placed PAD's metal.
         // An explicit port must still pass the normal geometric connectivity check.
         if (shapes.empty() && pad_terminal && share_pad_shapes && physical.design().netlistStorage().blockPins(pin_id).empty()) {
           auto& indices = routing.get_terminal_shape_idx_map();
           indices.try_emplace(terminal_name, indices.at(*pad_terminal));
         }
         if (!shapes.empty()) {
           auto& shape_indices = routing.get_terminal_shape_idx_map()[terminal_name];
           shape_indices.reserve(shape_indices.size() + shapes.size());
           for (auto& shape : shapes) {
             shape_indices.push_back(appendRoutingShape(routing, std::move(shape)));
           }
         }
       }});
  // A bidirectional PAD on a top-level output has no logical output
  // driver. Use its metal as the root of the undirected connectivity check.
  if (routing.get_driver_terminal_name().empty()) {
    if (input_io_driver) {
      routing.set_driver_terminal_name(*input_io_driver);
    } else if (pad_terminal && !physical.design().netlistStorage().blockTerms(net_id).empty()) {
      routing.set_driver_terminal_name(*pad_terminal);
    }
  }
  routing.set_terminal_routing_shape_num(static_cast<int32_t>(routing.get_routing_shape_list().size()));
}

void appendNetRouting(DefData& def_data, const eccdb::PhysicalDesignService& physical, const eccdb::DesignNetId net_id,
                      const std::string& net_name)
{
  auto& routing = def_data.get_physical_graph().getOrCreateNetRoutingGraph(net_name);
  physical.design().routingStorage().forEachNetWireShape(net_id, [&](const auto, const auto&, const auto shape_id, const auto& shape, const auto*) {
    appendRouteShape(routing, physical, shape_id, shape);
  });
  physical.design().routingStorage().forEachNetGeometry(
      net_id,
      {.rectangle = [&](const eccdb::DesignNetRectangle& rectangle) {
         if (physical.layerKind(eccdb::TechLayerId{rectangle.layer.entity()}) != eccdb::GeometryLayerKind::kRouting) {
           return;
         }
         appendRoutingShape(routing, toRoutingShape(physical, eccdb::TechLayerId{rectangle.layer.entity()}, rectangle.rectangle));
       },
       .polygon = [&](const eccdb::DesignNetPolygon& polygon) {
         if (physical.layerKind(eccdb::TechLayerId{polygon.layer.entity()}) != eccdb::GeometryLayerKind::kRouting) {
           return;
         }
         appendRoutingShape(routing, toRoutingShape(physical, eccdb::TechLayerId{polygon.layer.entity()}, polygonBounds(polygon.points)));
       },
       .via = [&](const eccdb::DesignNetVia& via) {
         for (const auto origin : via.origins) {
           appendVia(routing, physical,
                     {.tech_via = via.tech_via, .design_via = via.design_via, .origin = origin, .orientation = via.orientation});
         }
       }});
}

}  // namespace

NetlistData wrapLvsNetlist(const eccdb::DatabaseContext& context)
{
  if (context.library() == nullptr) {
    throw std::invalid_argument("native iLVS reference projection requires an EccDB library");
  }
  const auto& design = context.design();
  const auto& netlist = design.netlistStorage();
  const auto& library = *context.library();
  NetlistData result;
  if (design.globalStorage().hasInfo()) {
    result.set_design_name(design.globalStorage().info().name);
  }

  const auto terminalName = [&](const eccdb::DesignInstanceTermId pin_id) {
    const auto& pin = netlist.instanceTerm(pin_id);
    const auto& instance = netlist.instance(pin.instance);
    return instance.name + "/" + library.masterTermStorage().masterTerm(pin.master_term).name;
  };
  appendEntities(result, netlist, library);
  const SupplyClassifier supplies(netlist, library);
  const auto append = [&](const auto net_id, const auto& net, bool special) {
    const auto type = supplies.classify(net_id, net, special);
    if (isConstantSupply(net)) return;
    if (const auto* aliases = netlist.netAliases(net_id)) {
      result.get_net_alias_map()[net.name] = aliases->names;
    }
    if (type == ConnectType::kNone
        && (!special || (net.flags & eccdb::DesignNetFlag::kUnmodeledRouting) || netlist.specialNetWildcard(net_id))) {
      result.get_net_map().try_emplace(net.name);
    }
    const auto record = [&](const std::string& name) {
      if (type == ConnectType::kNone) {
        result.get_net_map()[net.name].get_terminal_name_list().push_back(name);
      } else {
        result.get_terminal_connect_type_map()[name] = type;
        result.get_pg_terminal_net_map()[name] = net.name;
      }
    };
    netlist.forEachConnectedInstanceTerm(net_id, [&](const auto pin_id) { record(terminalName(pin_id)); });
    for (const auto pin_id : netlist.blockTerms(net_id)) record(ioTerminalName(netlist.blockTerm(pin_id).name));
  };
  netlist.forEachRegularNet([&](const auto net_id, const auto& net) { append(net_id, net, false); });
  netlist.forEachSpecialNet([&](const auto net_id, const auto& net) { append(net_id, net, true); });

  result.normalize();
  return result;
}

void wrapDatabaseFromEccdb(eccdb::DatabaseContext* context, const NetlistData* reference_netlist)
{
  if (context == nullptr || context->technology() == nullptr || context->library() == nullptr) {
    LVSLOG.error(Loc::current(), "Native iLVS requires EccDB Design, Tech, and Library stores.");
    return;
  }
  if (reference_netlist == nullptr) {
    LVSLOG.error(Loc::current(), "Native iLVS requires an external reference netlist; it will not fall back to iDB.");
    return;
  }

  const eccdb::PhysicalDesignService physical{*context};
  const auto& design = context->design();
  const auto& netlist = design.netlistStorage();
  DefData def_data;
  if (physical.hasDesignInfo()) {
    def_data.set_design_name(design.globalStorage().info().name);
  }
  if (physical.hasDieArea()) {
    const auto die = physical.dieBounds();
    def_data.get_die().set_real_ll(die.ll_x, die.ll_y);
    def_data.get_die().set_real_ur(die.ur_x, die.ur_y);
  }

  appendEntities(def_data, netlist, *context->library());
  const SupplyClassifier supplies(netlist, *context->library());
  NetlistData reference = *reference_netlist;
  std::unordered_map<std::string, std::string> physical_net_names;
  // Keep an explicit SPECIALNETS rail's DEF spelling on both halves of a
  // split net. Signal names and the logical supply bindings use the decoded form.
  const auto graph_name = [&](const auto& net, bool special) {
    if (special && supplyType(net.use) != ConnectType::kNone) return net.name;
    if (!special && net.name.find('\\') != std::string::npos) {
      const auto rail = netlist.findSpecialNet(net.name);
      if (rail && supplyType(netlist.net(rail).use) != ConnectType::kNone) return net.name;
    }
    return lvsNetName(net.name);
  };
  physical.forEachRegularNet([&](const auto net_id, const auto& net) {
    const auto net_name = graph_name(net, false);
    registerLvsNetName(physical_net_names, net.name, net_name);
    const auto type = supplies.classify(net_id, net, false);
    if (type == ConnectType::kNone) restoreExportedWireName(reference, netlist, net_id, net.name, net_name);
    appendNetPins(def_data, physical, net_id, net_name, type);
  });

  physical.forEachSpecialNet([&](const auto net_id, const auto& net) {
    const auto net_name = graph_name(net, true);
    registerLvsNetName(physical_net_names, net.name, net_name);
    if (supplyType(net.use) != ConnectType::kNone) {
      registerLvsNetName(physical_net_names, net.name, lvsNetName(net.name));
    }
    appendNetPins(def_data, physical, net_id, net_name, supplies.classify(net_id, net, true));
  });

  // Terminal shapes form a prefix of each routing graph. Complete both DEF
  // sections first so a later pin cannot reclassify wires as terminals.
  physical.forEachRegularNet([&](const auto net_id, const auto& net) {
    appendNetRouting(def_data, physical, net_id, graph_name(net, false));
  });
  physical.forEachSpecialNet([&](const auto net_id, const auto& net) {
    appendNetRouting(def_data, physical, net_id, graph_name(net, true));
  });

  appendObstacles(def_data, physical);
  def_data.normalize();
  if (!reference.get_design_name().empty() && !def_data.get_design_name().empty() && reference.get_design_name() != def_data.get_design_name()) {
    LVSLOG.error(Loc::current(), "Native iLVS reference netlist design differs from EccDB: netlist='", reference.get_design_name(), "' design='",
                 def_data.get_design_name(), "'.");
  }
  auto& database = LVSDM.getDatabase();
  database.set_netlist_data(std::move(reference));
  database.set_def_data(std::move(def_data));
  LVSLOG.info(Loc::current(), "Wrapped native EccDB physical design: def_nets=", database.get_def_data().get_net_map().size(),
              " routing_nets=", database.get_def_data().get_physical_graph().get_net_routing_graph_list().size(), ".");
}

}  // namespace ilvs::detail

namespace eccdb::adapters {

ilvs::NetlistData wrapLvsNetlist(const DatabaseContext& context)
{
  return ilvs::detail::wrapLvsNetlist(context);
}

void bindLvsSource(ilvs::LVSInterface& interface, DatabaseContext* context, const ilvs::NetlistData* reference)
{
  if (context == nullptr) {
    interface.setDatabaseWrapper({});
    return;
  }

  interface.setDatabaseWrapper([context, reference] { ilvs::detail::wrapDatabaseFromEccdb(context, reference); });
}

}  // namespace eccdb::adapters

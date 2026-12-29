// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "tech/via_master/ViaArrayGeometry.h"
#include "FPInterfaceEccdb.h"

#include "FPInterface.hpp"
#include "FPInterfaceEccdbDetail.h"
#include "FPInterfaceEccdbGeometry.h"

#include <algorithm>
#include <boost/polygon/polygon.hpp>
#include <cstdint>
#include <fnmatch.h>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "DataManager.hpp"
#include "IOPadSource.hpp"
#include "PlacementTransform.hpp"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/netlist/storage/DesignNetlistStorage.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/via/ViaComponents.h"
#include "json.hpp"
#include "library/LibraryStore.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_port/model/MasterPortComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/floorplan/FloorplanService.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/instance/InstanceService.h"
#include "service/routing/RoutingService.h"
#include "tech/TechStore.h"
#include "tech/cut_layer/model/CutRuleComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

namespace ifp {
namespace eccdb_detail {
bool isMacro(eccdb::LibraryCellMasterType type) noexcept
{
  using Type = eccdb::LibraryCellMasterType;
  return type == Type::kBlock || type == Type::kBlockBlackbox || type == Type::kBlockSoft;
}

eccdb::DesignSignalUse toSignalUse(PGNetType type) noexcept
{
  switch (type) {
    case PGNetType::kPower:
      return eccdb::DesignSignalUse::kPower;
    case PGNetType::kGround:
      return eccdb::DesignSignalUse::kGround;
    default:
      return eccdb::DesignSignalUse::kNone;
  }
}
}  // namespace eccdb_detail

namespace {
using eccdb_detail::isMacro;
using eccdb_detail::toSignalUse;

PlacementOrientation toFpOrientation(eccdb::DesignOrientation orientation) noexcept
{
  switch (orientation) {
    case eccdb::DesignOrientation::kN:
      return PlacementOrientation::kN;
    case eccdb::DesignOrientation::kS:
      return PlacementOrientation::kS;
    case eccdb::DesignOrientation::kE:
      return PlacementOrientation::kE;
    case eccdb::DesignOrientation::kW:
      return PlacementOrientation::kW;
    case eccdb::DesignOrientation::kFN:
      return PlacementOrientation::kFN;
    case eccdb::DesignOrientation::kFS:
      return PlacementOrientation::kFS;
    case eccdb::DesignOrientation::kFE:
      return PlacementOrientation::kFE;
    case eccdb::DesignOrientation::kFW:
      return PlacementOrientation::kFW;
  }
  return PlacementOrientation::kNone;
}

std::string configuredCornerMaster(const Config& config)
{
  if (config.io_placer_mode != IOPlacerMode::kIOCell || !hasIOCellDefinition(config)) {
    return {};
  }
  ecc::NativeOperation operation(ecc::NativeOperation::nameOr("iFP"));
  const auto definition = resolveIOCellDefinitionJson(config);
  return definition.value("corner", nlohmann::json::object()).value("master", "");
}

bool isPad(eccdb::LibraryCellMasterType type) noexcept
{
  using Type = eccdb::LibraryCellMasterType;
  return type == Type::kPad || type == Type::kPadInput || type == Type::kPadOutput || type == Type::kPadInOut
         || type == Type::kPadPower;
}

bool isPadFiller(eccdb::LibraryCellMasterType type) noexcept
{
  return type == eccdb::LibraryCellMasterType::kPadSpacer;
}

bool isSpacer(eccdb::LibraryCellMasterType type) noexcept
{
  return type == eccdb::LibraryCellMasterType::kCoreSpacer;
}

bool isUtilizationCell(const eccdb::LibraryCellMaster& master, const CellMaster& cell)
{
  using Type = eccdb::LibraryCellMasterType;
  const auto type = master.type;
  if (cell.get_corner() || cell.get_pad() || cell.get_pad_filler() || cell.get_spacer() || type == Type::kPadAreaIo
      || type == Type::kCover || type == Type::kCoverBump || type == Type::kRing || type == Type::kCoreWelltap
      || type == Type::kCoreAntennaCell || (type >= Type::kEndcap && type <= Type::kEndcapBottomRight)) {
    return false;
  }
  // PG-only CORE decaps occupy rows but do not drive die sizing. A pinless CORE still counts.
  return type != Type::kCore || master.terms.empty() || cell.get_signal_pin_count() != 0;
}

bool isConfiguredSupply(const Config& config, const std::string& name)
{
  return !name.empty() && (config.core_power_net == name || config.core_ground_net == name
      || std::ranges::any_of(config.pg_connect_list, [&](const auto& rule) { return rule.get_net_name() == name; }));
}

bool isSupplyNet(const eccdb::DesignNet& net, const Config& config)
{
  return net.use == eccdb::DesignSignalUse::kPower || net.use == eccdb::DesignSignalUse::kGround || isConfiguredSupply(config, net.name);
}

bool isPGIOPin(const eccdb::DesignBlockTerm& pin, const eccdb::DesignNetlistStorage& netlist, const Config& config)
{
  return pin.use == eccdb::DesignSignalUse::kPower || pin.use == eccdb::DesignSignalUse::kGround
         || (pin.special_net && isSupplyNet(netlist.net(pin.special_net), config))
         || (pin.net && isConfiguredSupply(config, netlist.net(pin.net).name));
}

template <typename Visit>
void visitRectangles(const eccdb::PlanarGeometry& geometry, Visit visit)
{
  for (const auto& box : geometry.rects) visit(box);
  for (const auto& polygon : geometry.polygons) {
    for (const auto& box : eccdb::decomposePolygonToRectangles(polygon.points)) visit(box);
  }
}

IOPinDirection toFpIoDirection(eccdb::LibraryMasterTermDirection direction) noexcept
{
  using Direction = eccdb::LibraryMasterTermDirection;
  switch (direction) {
    case Direction::kInput: return IOPinDirection::kInput;
    case Direction::kOutput: return IOPinDirection::kOutput;
    case Direction::kOutputTriState: return IOPinDirection::kOutputTriState;
    case Direction::kInOut: return IOPinDirection::kInOut;
    case Direction::kFeedThru: return IOPinDirection::kFeedThru;
    case Direction::kNone: return IOPinDirection::kNone;
  }
  return IOPinDirection::kNone;
}

IOPinDirection toFpIoDirection(eccdb::DesignBlockTermDirection direction) noexcept
{
  switch (direction) {
    case eccdb::DesignBlockTermDirection::kInput:
      return IOPinDirection::kInput;
    case eccdb::DesignBlockTermDirection::kOutput:
      return IOPinDirection::kOutput;
    case eccdb::DesignBlockTermDirection::kInOut:
      return IOPinDirection::kInOut;
    case eccdb::DesignBlockTermDirection::kFeedThru:
      return IOPinDirection::kFeedThru;
    case eccdb::DesignBlockTermDirection::kNone:
      return IOPinDirection::kNone;
  }
  return IOPinDirection::kNone;
}

PGNetType toPgNetType(eccdb::DesignSignalUse use) noexcept
{
  switch (use) {
    case eccdb::DesignSignalUse::kPower:
      return PGNetType::kPower;
    case eccdb::DesignSignalUse::kGround:
      return PGNetType::kGround;
    default:
      return PGNetType::kNone;
  }
}



eccdb::Rect instanceBounds(const eccdb::DesignInstance& instance, const eccdb::LibraryCellMaster& master)
{
  const auto width = static_cast<int32_t>(master.width);
  const auto height = static_cast<int32_t>(master.height);
  if (width <= 0 || height <= 0) {
    return {instance.origin.x, instance.origin.y, instance.origin.x, instance.origin.y};
  }
  const bool quarter_turn = eccdb::isQuarterTurnOrientation(instance.orientation);
  return {instance.origin.x, instance.origin.y, instance.origin.x + (quarter_turn ? height : width),
          instance.origin.y + (quarter_turn ? width : height)};
}

// ECCDB stores LEF geometry relative to ORIGIN. iFP places geometry relative
// to the lower left of the master box. Translate once before orientation.
eccdb::Point masterOrigin(const eccdb::LibraryCellMaster& master)
{
  return {eccdb::checkedDbu(master.origin_x), eccdb::checkedDbu(master.origin_y)};
}

// Divide the sum of local endpoints once before placement. Polygon vertices
// supply a representative anchor when no rectangular ports are available.
struct PinAnchor
{
  int64_t sum_x = 0;
  int64_t sum_y = 0;
  int64_t count = 0;

  void add(eccdb::Point point)
  {
    sum_x += point.x;
    sum_y += point.y;
    ++count;
  }

  eccdb::PhysicalGeometryVisitor visitor()
  {
    return {.rectangle = [&](const eccdb::PhysicalLayerRect& shape) {
              add({shape.rectangle.ll_x, shape.rectangle.ll_y});
              add({shape.rectangle.ur_x, shape.rectangle.ur_y});
            },
            .polygon = [&](const eccdb::PhysicalLayerPolygon& shape) {
              for (const auto point : shape.points) {
                add(point);
              }
            }};
  }

  eccdb::Point location(eccdb::Point fallback = {}) const
  {
    return count == 0 ? fallback : eccdb::Point{static_cast<int32_t>(sum_x / count), static_cast<int32_t>(sum_y / count)};
  }
};

// A top-level IO pin may have an instance endpoint on its regular net.
std::optional<std::string> findIoCellName(const eccdb::PhysicalDesignService& physical, const eccdb::DesignBlockTerm& term)
{
  std::optional<std::string> result;
  physical.forEachNetPin(term.net, {
      .instance_pin = [&](auto, const auto&, const auto& instance, const auto& master_term) {
        if (!result && master_term.name != term.name) result = instance.name;
      }});
  return result;
}

void appendNetPins(const eccdb::PhysicalDesignService& physical, eccdb::DesignNetId net_id, Net& target, eccdb::DesignNetId already_seen = {})
{
  const bool supply = target.get_pdn() || isConfiguredSupply(FPDM.getConfig(), target.get_name());
  physical.forEachNetPin(net_id, {
      .instance_pin = [&](eccdb::DesignInstanceTermId, const eccdb::DesignInstanceTerm& term,
                           const eccdb::DesignInstance& instance, const eccdb::LibraryMasterTerm& master_term) {
        if (already_seen && term.net == already_seen) return;
        PinAnchor anchor;
        const auto visitor = anchor.visitor();
        for (const auto pin : physical.masterPorts(term.master_term)) {
          physical.forEachMasterPinGeometry(pin, visitor);
        }
        const auto origin = masterOrigin(physical.master(instance.master));
        auto offset = anchor.location();
        if (anchor.count) {
          offset.x = eccdb::checkedDbu(int64_t{offset.x} + origin.x);
          offset.y = eccdb::checkedDbu(int64_t{offset.y} + origin.y);
        }
        NetPin pin;
        pin.set_instance_name(instance.name);
        pin.set_pin_name(master_term.name);
        pin.set_direction(toFpIoDirection(master_term.direction));
        pin.set_is_clock(master_term.use == eccdb::LibraryMasterTermUse::kClock);
        pin.set_is_pdn(supply || master_term.use == eccdb::LibraryMasterTermUse::kPower || master_term.use == eccdb::LibraryMasterTermUse::kGround);
        pin.set_offset_x(offset.x);
        pin.set_offset_y(offset.y);
        const bool placed = instance.placement_status != eccdb::DesignPlacementStatus::kUnplaced;
        pin.set_placed(placed);
        if (placed) {
          const auto position = physical.placeInstanceMasterPoint(term.instance, offset);
          pin.set_coord(position.x, position.y);
        }
        target.get_net_pin_list().push_back(std::move(pin));
      },
      .io_pin = [&](eccdb::DesignBlockTermId term_id, const eccdb::DesignBlockTerm& term) {
        if (already_seen && term.net == already_seen) return;
        NetPin pin;
        pin.set_pin_name(term.name);
        pin.set_direction(toFpIoDirection(term.direction));
        pin.set_is_clock(term.use == eccdb::DesignSignalUse::kClock);
        pin.set_is_pdn(supply || term.use == eccdb::DesignSignalUse::kPower || term.use == eccdb::DesignSignalUse::kGround);
        pin.set_io(true);
        PinAnchor anchor;
        eccdb::Point fallback{};
        bool placed = false;
        physical.forEachBlockPin(term_id, [&](eccdb::DesignBlockPinId pin_id, const eccdb::DesignBlockPin& port) {
          if (port.placement_status == eccdb::DesignPlacementStatus::kUnplaced) {
            return;
          }
          if (!placed) {
            fallback = port.origin;
          }
          placed = true;
          physical.forEachBlockPinGeometry(pin_id, anchor.visitor());
        });
        pin.set_placed(placed);
        if (placed) {
          const auto position = anchor.location(fallback);
          pin.set_coord(position.x, position.y);
        }
        target.get_net_pin_list().push_back(std::move(pin));
      }});
  target.set_pin_num(static_cast<int32_t>(target.get_net_pin_list().size()));
}

void appendMacroPinRectangle(Instance& target, std::string_view pin_name, const eccdb::PhysicalLayerRect& rectangle,
                             const eccdb::PhysicalDesignService& physical)
{
  InstancePinShape shape;
  shape.set_pin_name(std::string{pin_name});
  shape.set_layer_name(physical.layerInfo(rectangle.layer).name);
  shape.set_rect(rectangle.rectangle.ll_x, rectangle.rectangle.ll_y, rectangle.rectangle.ur_x, rectangle.rectangle.ur_y);
  target.get_pin_shape_list().push_back(std::move(shape));
}

void appendMacroPinShapes(const eccdb::PhysicalDesignService& physical, const eccdb::LibraryCellMaster& master, bool use_master_geometry,
                          std::span<const eccdb::DesignInstanceTermId> terms, Instance& target)
{
  const auto [dx, dy] = masterOrigin(master);
  const auto append_via = [&](std::string_view pin_name, const eccdb::PhysicalViaPlacement& placement) {
    const auto append_rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
      appendMacroPinRectangle(target, pin_name, rectangle, physical);
    };
    if (placement.tech_via) {
      physical.forEachTechViaGeometry(placement.tech_via, placement.origin, placement.orientation,
                                      eccdb_detail::routingRectangles(physical, append_rectangle));
    } else if (placement.design_via) {
      physical.forEachDesignViaGeometry(placement.design_via, placement.origin, placement.orientation,
                                        eccdb_detail::routingRectangles(physical, append_rectangle));
    }
  };

  for (const auto term_id : terms) {
    const auto& instance_term = physical.instanceTerm(term_id);
    const auto& master_term = physical.masterTerm(instance_term.master_term);
    const auto append_geometry = [&](const eccdb::PhysicalLayerRect& rectangle) {
      appendMacroPinRectangle(target, master_term.name, rectangle, physical);
    };
    auto visitor = eccdb_detail::routingRectangles(physical, append_geometry);
    visitor.via = [&](const eccdb::PhysicalViaPlacement& placement) { append_via(master_term.name, placement); };
    for (const auto master_pin : physical.masterPorts(instance_term.master_term)) {
      if (use_master_geometry || dx || dy) {
        physical.forEachMasterPinGeometry(master_pin, visitor);
      } else {
        physical.forEachPlacedInstanceMasterPinGeometry(term_id, master_pin, visitor);
      }
    }
  }
  if (dx || dy) {
    for (auto& shape : target.get_pin_shape_list()) {
      const auto box = eccdb::Rect{shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y()}.offset(dx, dy);
      const PlanarRect local(box.ll_x, box.ll_y, box.ur_x, box.ur_y);
      const auto rect = use_master_geometry ? local : placeRect(target, local);
      shape.set_rect(rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y());
    }
  }
}

void clearNativeInput(Database& database)
{
  database.get_site_map().clear();
  database.get_cell_master_map().clear();
  database.get_routing_layer_list().clear();
  database.get_instance_list().clear();
  database.get_net_list().clear();
  database.get_io_pin_list().clear();
  database.get_pg_net_list().clear();
  database.get_pg_segment_list().clear();
  database.get_row_list().clear();
  database.get_macro_routing_blockage_list().clear();
  database.get_new_row_list().clear();
  database.get_track_list().clear();
  database.get_new_track_list().clear();
  database.get_instance_name_to_idx_map().clear();
  database.get_routing_layer_name_to_idx_map().clear();
  database.get_io_pin_name_to_idx_map().clear();
  database.get_pg_net_name_to_idx_map().clear();
  database.set_die_updated(false);
  database.set_core_updated(false);
  database.set_track_updated(false);
}

void rebuildNativeMaps(Database& database)
{
  auto& instances = database.get_instance_name_to_idx_map();
  for (int32_t index = 0; index < static_cast<int32_t>(database.get_instance_list().size()); ++index) {
    instances[database.get_instance_list()[index].get_name()] = index;
  }
  auto& layers = database.get_routing_layer_name_to_idx_map();
  for (int32_t index = 0; index < static_cast<int32_t>(database.get_routing_layer_list().size()); ++index) {
    layers[database.get_routing_layer_list()[index].get_name()] = index;
  }
  auto& pins = database.get_io_pin_name_to_idx_map();
  for (int32_t index = 0; index < static_cast<int32_t>(database.get_io_pin_list().size()); ++index) {
    pins[database.get_io_pin_list()[index].get_name()] = index;
  }
  auto& pg_nets = database.get_pg_net_name_to_idx_map();
  for (int32_t index = 0; index < static_cast<int32_t>(database.get_pg_net_list().size()); ++index) {
    pg_nets[database.get_pg_net_list()[index].get_name()] = index;
  }
}


}  // namespace

std::vector<PGDesignCutObstacle> EccdbFpSource::designCutObstacles(const std::set<std::string>& replaced_special_nets)
{
  namespace gtl = boost::polygon;
  using namespace boost::polygon::operators;
  using Box = gtl::rectangle_data<int32_t>;
  const eccdb::PhysicalDesignService physical{*_database_context};
  std::vector<PGDesignCutObstacle> obstacles;
  physical.forEachCutBlockage([&](auto, const eccdb::DesignBlockage& blockage) {
    if (blockage.flags & eccdb::DesignBlockageFlag::kExceptPgNet) return;
    gtl::polygon_90_set_data<int32_t> blocked;
    const auto box = [](const eccdb::Rect& r) { return Box(r.ll_x, r.ll_y, r.ur_x, r.ur_y); };
    visitRectangles(blockage.geometry, [&](const auto& r) { blocked += box(r); });
    if (blockage.component && physical.isPlaced(blockage.component)) {
      // Only the component's direct port boxes open windows in a cut blockage.
      gtl::polygon_90_set_data<int32_t> pins;
      for (auto term : physical.instanceTerms(blockage.component)) {
        physical.forEachPlacedInstancePinGeometry(term, {
            .rectangle = [&](const auto& r) {
              if (r.layer == blockage.layer) pins += box(r.rectangle);
            },
            .polygon = [&](const auto& polygon) {
              if (polygon.layer != blockage.layer) return;
              for (const auto& r : eccdb::decomposePolygonToRectangles(polygon.points)) pins += box(r);
            }});
      }
      blocked -= pins;
    }
    std::vector<Box> pieces;
    gtl::get_max_rectangles(pieces, blocked);
    for (const auto& r : pieces) {
      obstacles.push_back({physical.layerInfo(blockage.layer).name, {}, {gtl::xl(r), gtl::yl(r), gtl::xh(r), gtl::yh(r)}, blockage.spacing});
    }
  });

  const auto& routing = physical.design().routingStorage();
  const auto append_vias = [&](eccdb::DesignNetId id, const eccdb::DesignNet& net) {
    const auto append_cut = [&](eccdb::TechLayerId layer, const eccdb::Rect& r) {
      if (physical.layerKind(layer) == eccdb::GeometryLayerKind::kCut) {
        obstacles.push_back({physical.layerInfo(layer).name, net.name, {r.ll_x, r.ll_y, r.ur_x, r.ur_y}});
      }
    };
    routing.forEachNetWireShape(id, [&](auto, const auto&, auto shape_id, const auto& shape, const auto*) {
      if (std::holds_alternative<eccdb::DesignRouteVia>(shape.geometry)) {
        static_cast<void>(routing.forEachViaLayerBounds(shape_id, append_cut));
      }
    });
    routing.forEachNetGeometry(id, {.via = [&](const auto& via) { static_cast<void>(routing.forEachViaLayerBounds(via, append_cut)); }});
  };
  physical.forEachRegularNet(append_vias);
  physical.forEachSpecialNet([&](auto id, const auto& net) {
    if (!replaced_special_nets.contains(net.name)) append_vias(id, net);
  });
  return obstacles;
}

bool EccdbFpSource::loadMacroPinShapes(Instance& instance)
{
  const eccdb::PhysicalDesignService physical{*_database_context};
  const auto id = physical.design().netlistStorage().findInstance(instance.get_name());
  if (!id) return false;
  instance.get_pin_shape_list().clear();
  appendMacroPinShapes(physical, physical.master(physical.instance(id).master), true, physical.instanceTerms(id), instance);
  return true;
}

bool EccdbFpSource::hasExistingPGRouting(const std::string& name)
{
  const auto& design = _database_context->design();
  const auto& netlist = design.netlistStorage();
  const auto& routing = design.routingStorage();
  for (auto net : {netlist.findSpecialNet(name), netlist.findRegularNet(name)}) {
    if (!net) continue;
    if (!routing.netShapes(net).empty()) return true;
    for (const auto wire : routing.wireIds(net)) {
      if (!routing.shapeIds(wire).empty()) return true;
    }
  }
  return false;
}

std::vector<RetainedObstacle> EccdbFpSource::retainedRoutingObstacles(const std::set<std::string>& replaced_special_nets)
{
  const eccdb::PhysicalDesignService physical{*_database_context};
  const auto& routing = physical.design().routingStorage();
  std::vector<RetainedObstacle> obstacles;
  auto append = [&](eccdb::TechLayerId layer, const std::string& net, const eccdb::Rect& rect, int32_t spacing = 0) {
    if (!layer || rect.ll_x >= rect.ur_x || rect.ll_y >= rect.ur_y) return;
    const auto kind = physical.layerKind(layer);
    if (kind != eccdb::GeometryLayerKind::kRouting && kind != eccdb::GeometryLayerKind::kCut) return;
    obstacles.push_back({physical.layerInfo(layer).name, net, rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y,
                         std::max(0, spacing), kind == eccdb::GeometryLayerKind::kCut});
  };
  auto append_blockage = [&](auto, const eccdb::DesignBlockage& blockage) {
    if (blockage.flags & eccdb::DesignBlockageFlag::kExceptPgNet) return;
    int32_t spacing = blockage.spacing;
    if (blockage.design_rule_width > 0 && physical.layerKind(blockage.layer) == eccdb::GeometryLayerKind::kRouting) {
      spacing = std::max(spacing, _interface->getRoutingLayerSpacing(physical.layerInfo(blockage.layer).name, blockage.design_rule_width));
    }
    visitRectangles(blockage.geometry, [&](const auto& rect) { append(blockage.layer, {}, rect, spacing); });
  };
  physical.forEachRoutingBlockage(append_blockage);
  physical.forEachCutBlockage(append_blockage);

  auto append_net = [&](eccdb::DesignNetId id, const eccdb::DesignNet& net, bool special) {
    const std::string owner = special || isSupplyNet(net, FPDM.getConfig()) ? net.name : "";
    auto append_via_shape = [&](eccdb::TechLayerId layer, const eccdb::Rect& rect) { append(layer, owner, rect); };
    routing.forEachNetWireShape(id, [&](auto, const auto& wire, auto shape_id, const auto& shape, const auto*) {
      if (!special && wire.status != eccdb::DesignWireStatus::kFixed && wire.status != eccdb::DesignWireStatus::kCover) return;
      if (std::holds_alternative<eccdb::DesignRouteVia>(shape.geometry)) {
        static_cast<void>(routing.forEachViaLayerBounds(shape_id, append_via_shape));
      } else {
        append(eccdb::TechLayerId{shape.layer.entity()}, owner, routing.shapeBoundingBox(shape_id));
      }
    });
    routing.forEachNetGeometry(id, {
        .rectangle = [&](const auto& rect) { append(eccdb::TechLayerId{rect.layer.entity()}, owner, rect.rectangle); },
        .polygon = [&](const auto& polygon) {
          for (const auto& rect : eccdb::decomposePolygonToRectangles(polygon.points)) {
            append(eccdb::TechLayerId{polygon.layer.entity()}, owner, rect);
          }
        },
        .via = [&](const auto& via) { static_cast<void>(routing.forEachViaLayerBounds(via, append_via_shape)); }});
  };
  physical.forEachSpecialNet([&](auto id, const auto& net) {
    if (!replaced_special_nets.contains(net.name)) append_net(id, net, true);
  });
  physical.forEachRegularNet([&](auto id, const auto& net) { append_net(id, net, false); });
  return obstacles;
}

void EccdbFpSource::wrapDatabase(Database& database, bool use_macro_placement)
{
  if (_database_context == nullptr || _database_context->technology() == nullptr || _database_context->library() == nullptr) {
    throw std::logic_error("iFP native adapter requires a complete DatabaseContext");
  }
  auto& context = *_database_context;
  const auto& config = FPDM.getConfig();
  const auto corner_master = configuredCornerMaster(config);
  const eccdb::PhysicalDesignService physical{context};
  clearNativeInput(database);

  if (!physical.hasDesignInfo()) {
    throw std::invalid_argument("iFP native adapter requires DesignInfo");
  }
  const auto& info = physical.designInfo();
  if (info.database_units_per_micron <= 0) {
    throw std::invalid_argument("iFP native adapter requires positive design DBU");
  }
  database.set_design_name(info.name);
  database.set_micron_dbu(info.database_units_per_micron);
  database.set_manufacture_grid(physical.manufacturingGrid().value_or(1));

  physical.forEachSite([&](eccdb::LibrarySiteId, const eccdb::LibrarySite& source) {
    Site target;
    target.set_name(source.name);
    target.set_width(source.width);
    target.set_height(source.height);
    target.set_symmetry(source.symmetry_x, source.symmetry_y, source.symmetry_r90);
    switch (source.site_class) {
      case eccdb::LibrarySiteClass::kCore: target.set_site_class(SiteClass::kCore); break;
      case eccdb::LibrarySiteClass::kPad: target.set_site_class(SiteClass::kPad); break;
      case eccdb::LibrarySiteClass::kCorner: target.set_site_class(SiteClass::kCorner); break;
      default: break;
    }
    database.get_site_map().insert_or_assign(source.name, std::move(target));
  });
  std::unordered_set<eccdb::LibraryEntity> utilization_masters;
  physical.forEachMaster([&](eccdb::LibraryCellMasterId id, const eccdb::LibraryCellMaster& source) {
    CellMaster target;
    target.set_name(source.name);
    target.set_width(static_cast<int32_t>(source.width));
    target.set_height(static_cast<int32_t>(source.height));
    const auto origin = masterOrigin(source);
    target.set_origin_x(source.origin_x);
    target.set_origin_y(source.origin_y);
    target.set_symmetry_x(source.symmetry_x);
    target.set_symmetry_y(source.symmetry_y);
    target.set_pad(isPad(source.type));
    target.set_block(isMacro(source.type));
    target.set_pad_filler(source.pad_filler || isPadFiller(source.type));
    target.set_spacer(source.core_filler || isSpacer(source.type));
    // A directional corner may use a PAD site, while PRE/POST endcaps still require rows.
    using Type = eccdb::LibraryCellMasterType;
    const bool corner_endcap = source.type >= Type::kEndcapTopLeft && source.type <= Type::kEndcapBottomRight;
    const bool corner_site = source.site && physical.site(*source.site).site_class == eccdb::LibrarySiteClass::kCorner;
    target.set_corner(corner_endcap || corner_site || (!corner_master.empty() && source.name == corner_master));
    for (auto term_id : context.library()->masterTermStorage().masterTerms(id)) {
      const auto& term = physical.masterTerm(term_id);
      const bool power = term.use == eccdb::LibraryMasterTermUse::kPower;
      const bool pg = power || term.use == eccdb::LibraryMasterTermUse::kGround;
      target.get_pin_directions()[term.name] = toFpIoDirection(term.direction);
      if (term.use == eccdb::LibraryMasterTermUse::kClock && term.direction == eccdb::LibraryMasterTermDirection::kInput) {
        target.set_sequential(true);
      }
      if (!pg) target.set_signal_pin_count(target.get_signal_pin_count() + 1);
      double center_x = 0, center_y = 0;
      size_t rectangles = 0;
      if (pg) {
        target.get_pg_pin_types().emplace(term.name, power ? PGNetType::kPower : PGNetType::kGround);
      }
      auto& shapes = pg ? target.get_pg_pin_shapes() : target.get_obstruction_shapes();
      int32_t port_index = 0;
      for (const auto pin : physical.masterPorts(term_id)) {
        const auto& port = context.library()->masterPortStorage().masterPort(pin);
        const auto import_shape = [&](eccdb::TechLayerId layer, const eccdb::Rect& raw_box, const eccdb::Point* via_origin) {
          const auto kind = physical.layerKind(layer);
          if (kind != eccdb::GeometryLayerKind::kCut && (via_origin || kind != eccdb::GeometryLayerKind::kRouting)) return;
          InstancePinShape shape;
          shape.set_pin_name(term.name);
          shape.set_layer_name(physical.layerInfo(layer).name);
          shape.set_port_idx(port_index);
          shape.set_core_port(port.port_class == eccdb::LibraryMasterPortClass::kCore);
          const auto box = via_origin ? raw_box : raw_box.offset(origin.x, origin.y);
          shape.set_rect(box.ll_x, box.ll_y, box.ur_x, box.ur_y);
          if (via_origin) {
            target.get_pin_via_cuts().push_back({eccdb::checkedDbu(int64_t{via_origin->x} + origin.x),
                                                 eccdb::checkedDbu(int64_t{via_origin->y} + origin.y), std::move(shape)});
            return;
          }
          if (kind == eccdb::GeometryLayerKind::kCut) {
            target.get_pin_cut_shapes().push_back(std::move(shape));
            return;
          }
          if (!pg) {
            target.get_signal_pin_shapes().push_back(shape);
            center_x += 0.5 * box.ll_x + 0.5 * box.ur_x;
            center_y += 0.5 * box.ll_y + 0.5 * box.ur_y;
            ++rectangles;
          }
          shapes.push_back(std::move(shape));
        };
        for (const auto& clause : port.layer_clauses) {
          visitRectangles(clause.geometry, [&](const auto& box) { import_shape(clause.layer, box, nullptr); });
        }
        for (const auto& via : port.vias) {
          // Keep cuts relative to the via. Placement rotates only its center.
          physical.forEachTechViaGeometry(via.via, {
              .rectangle = [&](const auto& rect) { import_shape(rect.layer, rect.rectangle, &via.origin); },
              .polygon = [&](const auto& polygon) {
                for (const auto& box : eccdb::decomposePolygonToRectangles(polygon.points)) import_shape(polygon.layer, box, &via.origin);
              }});
        }
        ++port_index;
      }
      if (rectangles) target.get_pin_centers_dbu()[term.name] = {center_x / rectangles, center_y / rectangles};
    }
    const auto& masters = context.library()->cellMasterStorage();
    if (masters.hasObs(id)) {
      for (const auto& clause : masters.obs(id).layer_clauses) {
        const auto kind = physical.layerKind(clause.layer);
        if (kind != eccdb::GeometryLayerKind::kCut && kind != eccdb::GeometryLayerKind::kRouting) continue;
        visitRectangles(clause.geometry, [&](const auto& raw_box) {
          const auto box = raw_box.offset(origin.x, origin.y);
          InstancePinShape obstruction;
          obstruction.set_layer_name(physical.layerInfo(clause.layer).name);
          obstruction.set_rect(box.ll_x, box.ll_y, box.ur_x, box.ur_y);
          obstruction.set_obs_spacing((clause.flags & eccdb::LibraryObsLayerFlag::kHasSpacing) ? clause.spacing : 0);
          if (kind == eccdb::GeometryLayerKind::kCut) {
            target.get_cut_obstruction_shapes().push_back(std::move(obstruction));
          } else {
            target.get_obstruction_shapes().push_back(obstruction);
            target.get_obs_only_shapes().push_back(std::move(obstruction));
          }
        });
      }
    }
    if (isUtilizationCell(source, target)) utilization_masters.insert(id.entity());
    database.get_cell_master_map().insert_or_assign(source.name, std::move(target));
  });

  eccdb_detail::importRoutingLayers(physical, database);

  if (physical.hasDieArea()) {
    const auto bounds = physical.dieBounds();
    database.get_die().set_rect(bounds.ll_x, bounds.ll_y, bounds.ur_x, bounds.ur_y);
  }
  database.get_core().set_core_site_name(config.die_site_name);
  if (physical.hasCoreArea()) {
    const auto bounds = physical.coreBounds();
    database.get_core().set_rect(bounds.ll_x, bounds.ll_y, bounds.ur_x, bounds.ur_y);
  }
  physical.forEachRow([&](eccdb::DesignRowId row_id, const eccdb::DesignRow& source) {
    const auto& site = physical.site(source.site);
    const auto bounds = physical.rowBounds(row_id);
    Row target;
    target.set_name(source.name);
    target.set_site_name(site.name);
    target.set_site_origin_x(source.origin.x);
    target.set_y(source.origin.y);
    target.set_orient(toFpOrientation(source.orientation));
    target.set_rect(bounds.ll_x, bounds.ll_y, bounds.ur_x, bounds.ur_y);
    if (!physical.hasCoreArea()) {
      auto& core = database.get_core();
      if (database.get_row_list().empty()) {
        core.set_rect(bounds.ll_x, bounds.ll_y, bounds.ur_x, bounds.ur_y);
      } else {
        core.set_rect(std::min(core.get_ll_x(), bounds.ll_x), std::min(core.get_ll_y(), bounds.ll_y),
                      std::max(core.get_ur_x(), bounds.ur_x), std::max(core.get_ur_y(), bounds.ur_y));
      }
    }
    database.get_row_list().push_back(std::move(target));
  });

  uint64_t cell_area = 0;
  physical.forEachInstance([&](eccdb::DesignInstanceId, const eccdb::DesignInstance& source,
                              std::span<const eccdb::DesignInstanceTermId> terms) {
    const auto& master = physical.master(source.master);
    Instance target;
    target.set_name(source.name);
    const bool from_netlist = source.source != eccdb::DesignInstanceSource::kDist;
    const bool utilization = from_netlist && utilization_masters.contains(source.master.entity());
    target.set_from_netlist(from_netlist);
    target.set_utilization_cell(utilization);
    target.set_master_name(master.name);
    target.set_orient(toFpOrientation(source.orientation));
    target.set_width(static_cast<int32_t>(master.width));
    target.set_height(static_cast<int32_t>(master.height));
    target.set_macro(isMacro(master.type));
    target.set_fixed(source.placement_status == eccdb::DesignPlacementStatus::kFixed);
    target.set_cover(source.placement_status == eccdb::DesignPlacementStatus::kCover);
    target.set_placed(source.placement_status != eccdb::DesignPlacementStatus::kUnplaced);
    if (target.get_placed()) {
      target.set_coord(source.origin.x, source.origin.y);
      const auto bounds = instanceBounds(source, master);
      target.set_bounding_rect(bounds.ll_x, bounds.ll_y, bounds.ur_x, bounds.ur_y);
      if (target.get_macro() && (source.flags & eccdb::DesignInstanceFlag::kHasHalo)) {
        const auto& halo = source.halo;
        target.set_imported_placement_halo_rect(PlanarRect(
            eccdb::checkedDbu(int64_t{bounds.ll_x} - halo.left), eccdb::checkedDbu(int64_t{bounds.ll_y} - halo.bottom),
            eccdb::checkedDbu(int64_t{bounds.ur_x} + halo.right), eccdb::checkedDbu(int64_t{bounds.ur_y} + halo.top)));
        target.set_has_imported_placement_halo(true);
      }
    }
    const bool pad = isPad(master.type);
    if (pad || target.get_macro()) {
      appendMacroPinShapes(physical, master, pad || use_macro_placement || !target.get_placed(), terms, target);
    }
    if (utilization) {
      const auto area = uint64_t{master.width} * master.height;
      if (area > std::numeric_limits<uint64_t>::max() - cell_area) {
        throw std::overflow_error("iFP core demand exceeds the DBU area range");
      }
      cell_area += area;
    }
    database.get_instance_list().push_back(std::move(target));
  });
  database.set_cell_area(static_cast<double>(cell_area) / info.database_units_per_micron / info.database_units_per_micron);

  const auto& netlist = physical.design().netlistStorage();
  if (!_macro_only && config.io_placer_mode == IOPlacerMode::kIOCell) {
    auto ensure_supply = [&](const std::string& name, PGNetType type) {
      if (!name.empty() && !netlist.findRegularNet(name) && !netlist.findSpecialNet(name)) {
        static_cast<void>(context.design().netlistStorage().createNet({.name = name, .use = toSignalUse(type)}));
      }
    };
    auto pattern_matches = [](const std::string& pattern, const std::string& value) {
      return pattern == "*" || fnmatch(pattern.c_str(), value.c_str(), 0) == 0;
    };
    const auto& masters = database.get_cell_master_map();
    const std::set<std::string> required_nets(config.pg_required_net_list.begin(), config.pg_required_net_list.end());
    auto rule_has_target = [&](const PGGlobalConnect& rule) {
      if ((rule.get_instance_pattern() == "*" && rule.get_master_pattern() == "*") || required_nets.contains(rule.get_net_name())) {
        return true;
      }
      for (const Instance& instance : database.get_instance_list()) {
        if (instance.is_delete_instance() || !pattern_matches(rule.get_instance_pattern(), instance.get_name())
            || !pattern_matches(rule.get_master_pattern(), instance.get_master_name())) {
          continue;
        }
        if (const auto it = masters.find(instance.get_master_name()); it != masters.end()) {
          if (it->second.get_pg_pin_types().contains(rule.get_pin_name())) {
            return true;
          }
        } else {
          for (const auto& shape : instance.get_pin_shape_list()) {
            if (shape.get_pin_name() == rule.get_pin_name()) {
              return true;
            }
          }
        }
      }
      return false;
    };
    for (const auto& rule : config.pg_connect_list) {
      if (rule_has_target(rule)) {
        ensure_supply(rule.get_net_name(), rule.get_net_type());
      }
    }
    ensure_supply(config.core_power_net, PGNetType::kPower);
    ensure_supply(config.core_ground_net, PGNetType::kGround);
  }

  const auto append_supply = [&](Net& target, eccdb::DesignNetId id, eccdb::DesignNetId regular) {
    const auto& supply = netlist.net(id);
    target.set_pdn(true);
    target.set_power(target.get_power() || supply.use == eccdb::DesignSignalUse::kPower);
    target.set_ground(target.get_ground() || supply.use == eccdb::DesignSignalUse::kGround);
    appendNetPins(physical, id, target, regular);
  };
  physical.forEachRegularNet([&](eccdb::DesignNetId net_id, const eccdb::DesignNet& source) {
    Net target;
    target.set_name(source.name);
    target.set_clock(source.use == eccdb::DesignSignalUse::kClock);
    target.set_pdn(toPgNetType(source.use) != PGNetType::kNone);
    target.set_power(source.use == eccdb::DesignSignalUse::kPower);
    target.set_ground(source.use == eccdb::DesignSignalUse::kGround);
    appendNetPins(physical, net_id, target);
    if (const auto id = netlist.findSpecialNet(source.name); id && isSupplyNet(netlist.net(id), config)) {
      append_supply(target, id, net_id);
    }
    database.get_net_list().push_back(std::move(target));
  });

  // Preserve a whole-design PG binding only when all existing occurrences of
  // that terminal agree. Multiple supply domains keep explicit bindings.
  std::unordered_map<std::string_view, eccdb::DesignNetId> pin_net_by_name;
  physical.forEachInstanceTerm([&](eccdb::DesignInstanceTermId term_id, const eccdb::DesignInstanceTerm& term) {
    const auto& name = physical.masterTerm(term.master_term).name;
    const auto special_net = netlist.specialNetForInstanceTerm(term_id);
    auto [existing, inserted] = pin_net_by_name.try_emplace(name, special_net);
    if (!inserted && existing->second != special_net) {
      existing->second = {};
    }
  });
  physical.forEachSpecialNet([&](eccdb::DesignNetId id, const eccdb::DesignNet& net) {
    if (isSupplyNet(net, config) && !netlist.findRegularNet(net.name)) {
      auto& supply = database.get_net_list().emplace_back();
      supply.set_name(net.name);
      append_supply(supply, id, {});
    }
    PGNet target;
    target.set_name(net.name);
    target.set_type(toPgNetType(net.use));
    if (const auto* wildcard = netlist.specialNetWildcard(id)) {
      for (const auto& selector : wildcard->selectors) {
        target.add_instance_pin(selector.term_name);
      }
    }
    physical.forEachNetPin(id, {.instance_pin = [&](eccdb::DesignInstanceTermId, const eccdb::DesignInstanceTerm&,
                                                   const eccdb::DesignInstance& instance, const eccdb::LibraryMasterTerm& term) {
                                 target.add_instance_pin(instance.name, term.name);
                                 if (pin_net_by_name.at(term.name) == id) {
                                   target.add_instance_pin(term.name);
                                 }
                               },
                               .io_pin = [&](eccdb::DesignBlockTermId, const eccdb::DesignBlockTerm& term) {
                                 target.add_io_pin(term.name, toFpIoDirection(term.direction));
                               }});
    database.get_pg_net_list().push_back(std::move(target));
  });

  physical.forEachBlockTerm([&](eccdb::DesignBlockTermId id, const eccdb::DesignBlockTerm& source) {
    IOPin target;
    target.set_name(source.name);
    if (config.io_placer_mode != IOPlacerMode::kIOCell && source.net) {
      if (const auto instance_name = findIoCellName(physical, source)) target.set_instance_name(*instance_name);
    }
    target.set_special_net(isPGIOPin(source, netlist, config));
    const auto ports = physical.blockPins(id);
    target.set_port_exist(!ports.empty()
                          && (physical.blockPin(ports.front()).flags & eccdb::DesignBlockPinFlag::kExplicit) != 0u);
    if (!ports.empty()) {
      const auto& first = physical.blockPin(ports.front());
      target.set_coord(first.origin.x, first.origin.y);
      target.set_orient(toFpOrientation(first.orientation));
      target.set_placed(first.placement_status != eccdb::DesignPlacementStatus::kUnplaced);
      target.set_fixed(first.placement_status == eccdb::DesignPlacementStatus::kFixed);
      for (const auto port_id : ports) {
        const auto& port = physical.blockPin(port_id);
        for (const auto& shape : port.rectangles) {
          IOPort wrapped;
          wrapped.set_layer_name(physical.layerInfo(shape.layer).name);
          wrapped.set_rect(shape.rectangle.ll_x, shape.rectangle.ll_y, shape.rectangle.ur_x, shape.rectangle.ur_y);
          wrapped.set_coord(port.origin.x, port.origin.y);
          wrapped.set_placed(port.placement_status != eccdb::DesignPlacementStatus::kUnplaced);
          target.get_port_list().push_back(std::move(wrapped));
        }
      }
    }
    database.get_io_pin_list().push_back(std::move(target));
  });
  // EnTT visits block terminals in reverse storage order. Match the port
  // sequence exposed to placement, before building the name-to-index map.
  std::ranges::reverse(database.get_io_pin_list());
  rebuildNativeMaps(database);
}


}  // namespace ifp

namespace eccdb::adapters {

void bindFpSource(ifp::FPInterface& interface, DatabaseContext* context, bool macro_only)
{
  if (context == nullptr) {
    interface.setDesignSource(std::shared_ptr<ifp::FPDesignSource>{});
    return;
  }
  interface.setDesignSource(std::make_shared<ifp::EccdbFpSource>(interface, context, macro_only));
}

}  // namespace eccdb::adapters

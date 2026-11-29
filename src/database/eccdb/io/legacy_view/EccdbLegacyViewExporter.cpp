// SPDX-License-Identifier: MulanPSL-2.0

#include "EccdbLegacyViewExporter.h"

#include <algorithm>
#include <array>
#include <bit>
#include <fstream>
#include <limits>
#include <unordered_map>

#include "LegacyViewWriter.h"
#include "ThumbnailRenderer.h"
#include "design/floorplan/model/DefFloorplanComponents.h"
#include "design/geometry/DesignInstanceSpatialIndex.h"
#include "geometry/PhysicalDesignService.h"
#include "geometry/PolygonRectDecomposer.h"
#include "library/cell_master/model/MasterObsComponents.h"
#include "session/ChipSession.h"
#include "session/ClockTreePack.h"
#include "session/SignoffDrcPack.h"

namespace eccdb {
namespace {

using namespace ecc::geometry;
using legacy_view::SnapshotWriteOptions;

Rect32 legacyRect(Rect box)
{
  return {box.ll_x, box.ll_y, box.ur_x, box.ur_y};
}

OwnerRef viaOwner(OwnerRef parent)
{
  parent.owner_id = (static_cast<OwnerId>(parent.type) << 56U) | (parent.owner_id & 0x00ffffffffffffffULL);
  parent.type = OwnerType::kVia;
  return parent;
}

std::string symmetry(bool x, bool y, bool r90)
{
  std::string result;
  for (const auto token : {x ? "X" : "", y ? "Y" : "", r90 ? "R90" : ""}) {
    if (*token) {
      if (!result.empty())
        result += ',';
      result += token;
    }
  }
  return result;
}

std::string_view masterType(LibraryCellMasterType type)
{
  constexpr std::array names{
      "unknown", "COVER",         "COVER BUMP",   "RING",           "BLOCK",           "BLOCK BLACKBOX",    "BLOCK SOFT",
      "PAD",     "PAD INPUT",     "PAD OUTPUT",   "PAD INOUT",      "PAD POWER",       "PAD SPACER",        "PAD AREAIO",
      "CORE",    "CORE FEEDTHRU", "CORE TIEHIGH", "CORE TIELOW",    "CORE SPACER",     "CORE ANTENNACELL",  "CORE WELLTAP",
      "ENDCAP",  "ENDCAP PRE",    "ENDCAP POST",  "ENDCAP TOPLEFT", "ENDCAP TOPRIGHT", "ENDCAP BOTTOMLEFT", "ENDCAP BOTTOMRIGHT"};
  return names.at(static_cast<size_t>(type));
}

std::string_view netKind(DesignSignalUse use)
{
  switch (use) {
    case DesignSignalUse::kClock:
      return "clock";
    case DesignSignalUse::kPower:
      return "power";
    case DesignSignalUse::kGround:
      return "ground";
    case DesignSignalUse::kNone:
    case DesignSignalUse::kSignal:
      return "signal";
    default:
      return "other";
  }
}

template <class To, class From>
void copyClockRecords(std::vector<To>& result, const std::vector<From>& records)
{
  result.reserve(records.size());
  for (const auto& record : records)
    result.push_back(std::bit_cast<To>(record));
}

// DEF signals marked USE CLOCK can provide a topology view before timing
// data is attached. A real clock pack takes precedence.
ClockTreePack clockTopology(const PhysicalDesignService& physical, const ClockTreePack* stage)
{
  ClockTreePack pack;
  if (stage)
    pack.meta = stage->meta;
  pack.meta.dbu_per_micron = physical.databaseUnitsPerMicron();
  const auto string = [&](std::string_view value, uint32_t& offset, uint32_t& size) {
    if (value.empty())
      return;
    offset = static_cast<uint32_t>(pack.strings.size());
    size = static_cast<uint32_t>(value.size());
    pack.strings.append(value);
  };
  struct Endpoint
  {
    std::string_view instance;
    std::string_view pin;
    std::string_view master;
    std::optional<Point> position;
    bool driver;
  };
  physical.forEachRegularNet([&](DesignNetId id, const DesignNet& net) {
    if (net.use != DesignSignalUse::kClock)
      return;
    std::vector<Endpoint> endpoints;
    physical.forEachNetPin(
        id,
        {[&](auto, const DesignInstancePin&, const DesignInstance& instance, const LibraryMasterTerm& term) {
           endpoints.push_back(
               {instance.name, term.name, physical.master(instance.master).name,
                instance.placement_status != DesignPlacementStatus::kUnplaced ? std::optional{instance.origin} : std::nullopt,
                term.direction == LibraryMasterTermDirection::kOutput});
         },
         [&](auto pin_id, const DesignIoPin& pin) {
           std::optional<Rect> bounds;
           physical.forEachIoPinGeometry(pin_id, {.rectangle = [&](const PhysicalLayerRect& shape) {
                                           bounds = bounds ? bounds->united(shape.rectangle) : shape.rectangle;
                                         }});
           endpoints.push_back(
               {{}, pin.name, {}, bounds ? std::optional{bounds->center()} : std::nullopt, pin.direction == DesignIoPinDirection::kInput});
         }});
    const auto source = std::find_if(endpoints.begin(), endpoints.end(), [](const Endpoint& endpoint) { return endpoint.driver; });
    if (source == endpoints.end())
      return;
    const auto first = static_cast<uint32_t>(pack.nodes.size());
    const auto root = first + static_cast<uint32_t>(source - endpoints.begin());
    auto& clock = pack.clocks.emplace_back();
    clock.clock_id = static_cast<uint32_t>(pack.clocks.size() - 1);
    clock.root_node_first = static_cast<uint32_t>(pack.roots.size());
    clock.root_node_count = 1;
    clock.node_first = first;
    clock.node_count = static_cast<uint32_t>(endpoints.size());
    clock.edge_first = static_cast<uint32_t>(pack.edges.size());
    clock.flags = kClockNameValid | kClockRootsValid | kClockTopologyValid;
    string(net.name, clock.name_offset, clock.name_size);
    pack.roots.push_back(root);
    for (const auto& endpoint : endpoints) {
      auto& node = pack.nodes.emplace_back();
      node.node_id = static_cast<uint32_t>(pack.nodes.size() - 1);
      node.clock_id = clock.clock_id;
      if (node.node_id == root) {
        node.kind = static_cast<uint8_t>(endpoint.instance.empty() ? ClockNodeKind::kRootPort : ClockNodeKind::kInternalRoot);
        node.flags = kClockNodeRoot;
      } else if (!endpoint.driver) {
        node.kind = static_cast<uint8_t>(ClockNodeKind::kSink);
        node.flags = kClockNodeSink;
        ++clock.sink_count;
        auto& edge = pack.edges.emplace_back();
        edge.edge_id = static_cast<uint32_t>(pack.edges.size() - 1);
        edge.from_node = root;
        edge.to_node = node.node_id;
        edge.kind = static_cast<uint8_t>(ClockEdgeKind::kNet);
        edge.net_offset = clock.name_offset;
        edge.net_size = clock.name_size;
        ++clock.edge_count;
      }
      if (endpoint.position) {
        node.flags |= kClockNodePositionValid;
        node.x = endpoint.position->x;
        node.y = endpoint.position->y;
      }
      string(endpoint.instance, node.instance_offset, node.instance_size);
      string(endpoint.pin, node.pin_offset, node.pin_size);
      string(endpoint.master, node.master_offset, node.master_size);
    }
  });
  pack.meta.status = static_cast<uint16_t>(pack.clocks.empty() ? ClockTreeStatus::kNoClocks : ClockTreeStatus::kTopologyOnly);
  pack.meta.clock_count = static_cast<uint32_t>(pack.clocks.size());
  pack.meta.root_count = static_cast<uint32_t>(pack.roots.size());
  pack.meta.node_count = pack.nodes.size();
  pack.meta.edge_count = pack.edges.size();
  pack.meta.string_size = pack.strings.size();
  return pack;
}

ecc::geometry::ClockTreeSnapshot clockSnapshot(const ClockTreePack& pack, const GeometryStore& store)
{
  ecc::geometry::ClockTreeSnapshot snapshot;
  snapshot.meta = std::bit_cast<ecc::geometry::ClockTreeMetaRecord>(pack.meta);
  copyClockRecords(snapshot.clocks, pack.clocks);
  copyClockRecords(snapshot.nodes, pack.nodes);
  copyClockRecords(snapshot.edges, pack.edges);
  copyClockRecords(snapshot.timing, pack.timing);
  snapshot.roots = pack.roots;
  snapshot.strings = pack.strings;
  // Owner indices belong to the source snapshot. Rebind them by pin name in
  // the exported owner table, whose layout is independent of domain packs.
  for (auto& node : snapshot.nodes) {
    node.flags &= ~ecc::geometry::kClockNodeOwnerValid;
    node.owner_index = UINT32_MAX;
  }
  std::unordered_map<uint32_t, std::string_view> instances;
  std::unordered_map<std::string, uint32_t> owners;
  for (const auto& record : store.name_records()) {
    if (record.owner_type != OwnerType::kInstanceBBox)
      continue;
    const auto shapes = store.query_owner(record.owner_type, record.owner_id);
    if (!shapes.empty()) {
      const auto* name = reinterpret_cast<const char*>(store.name_payloads().data() + record.name_offset);
      instances.emplace(store.owner_of(shapes.front()).path0, std::string_view(name, record.name_size));
    }
  }
  for (const auto& record : store.name_records()) {
    if (record.owner_type != OwnerType::kInstancePinPortShape && record.owner_type != OwnerType::kIoPinPortShape)
      continue;
    const auto shapes = store.query_owner(record.owner_type, record.owner_id);
    if (!shapes.empty()) {
      const auto& shape = *store.find_shape(shapes.front());
      const auto* pin = reinterpret_cast<const char*>(store.name_payloads().data() + record.name_offset);
      std::string name;
      if (record.owner_type == OwnerType::kInstancePinPortShape) {
        const auto instance = instances.find(store.owners()[shape.owner_index].path0);
        if (instance == instances.end())
          continue;
        name = instance->second;
        name += '/';
      }
      name.append(pin, record.name_size);
      owners.try_emplace(std::move(name), shape.owner_index);
    }
  }
  for (auto& node : snapshot.nodes) {
    const auto pin = snapshot.strings.substr(node.pin_offset, node.pin_size);
    const auto instance = snapshot.strings.substr(node.instance_offset, node.instance_size);
    auto found = owners.find(instance.empty() ? pin : instance + "/" + pin);
    if (found == owners.end())
      found = owners.find(pin);
    if (found != owners.end()) {
      node.owner_index = found->second;
      node.flags |= ecc::geometry::kClockNodeOwnerValid;
    }
  }
  return snapshot;
}

class Snapshot
{
 public:
  Snapshot(const ChipSession& session, const std::filesystem::path& directory) : options{directory}, _physical(session.context())
  {
    options.design_name = _physical.designInfo().name;
    options.design_version = "5.8";
    options.dbu_per_micron = _physical.databaseUnitsPerMicron();
    options.manufacture_grid = _physical.manufacturingGrid().value_or(-1);
    catalog();
    layout();
    instances();
    nets();
    for (size_t module_id = 0; module_id < session.hierarchy().moduleCount(); ++module_id) {
      const auto& module = session.hierarchy().module(static_cast<DesignModuleId>(module_id));
      for (const auto& bus : module.buses) {
        auto& row = options.buses.emplace_back(GeometryBusMetadata{
            .name = bus.name, .bus_type = "net", .left = static_cast<uint32_t>(bus.left), .right = static_cast<uint32_t>(bus.right)});
        for (const auto bit : bus.bits)
          row.net_names.push_back(module.nets.at(bit).name);
        row.net_count = static_cast<uint32_t>(row.net_names.size());
      }
    }
    store.clear_delta_events();
  }

  SnapshotWriteOptions options;
  GeometryStore store;

 private:
  LayerId layerId(TechLayerId layer) const
  {
    const auto found = _layers.find(layer.packed());
    return found == _layers.end() ? 0 : found->second;
  }

  std::string layerName(auto layer) const { return layer ? _physical.layerInfo(TechLayerId{layer.entity()}).name : ""; }

  void rectangle(TechLayerId layer, Rect rect, OwnerRef owner)
  {
    if (rect.hasArea())
      store.add_rect(layerId(layer), legacyRect(rect), owner);
  }

  void polygon(TechLayerId layer, std::span<const Point> points, OwnerRef owner)
  {
    for (const auto rect : decomposePolygonToRectangles(points)) {
      rectangle(layer, rect, owner);
      ++owner.path3;
    }
  }

  PhysicalGeometryVisitor shapes(OwnerRef owner)
  {
    return {[this, owner](const PhysicalLayerRect& shape) { rectangle(TechLayerId{shape.layer.entity()}, shape.rectangle, owner); },
            [this, owner](const PhysicalLayerPolygon& shape) { polygon(TechLayerId{shape.layer.entity()}, shape.points, owner); },
            [this, owner](const PhysicalViaPlacement& placement) {
              via(placement.tech_via, placement.design_via, placement.origin, placement.orientation, viaOwner(owner));
            }};
  }

  void via(TechViaMasterId tech, DesignViaId design, Point position, DesignOrientation orientation, OwnerRef owner)
  {
    const auto name = _physical.viaName(tech, design);
    if (!name.empty()) {
      owner.name_id = store.add_local_name(std::string(name));
    }
    const auto visitor = shapes(owner);
    if (tech)
      _physical.forEachTechViaGeometry(tech, position, orientation, visitor);
    if (design)
      _physical.forEachDesignViaGeometry(design, position, orientation, visitor);
  }

  bool hasCore() const { return _physical.hasCoreArea() || _physical.design().floorplanStorage().rowCount() != 0; }
  void catalog();
  void layout();
  void instances();
  void nets();

  PhysicalDesignService _physical;
  std::unordered_map<uint64_t, LayerId> _layers;
};

void Snapshot::catalog()
{
  const auto add = [&](auto layer, uint32_t order, const TechLayerInfo& info, std::string type) -> GeometryLayerMetadata& {
    if (order >= std::numeric_limits<LayerId>::max())
      throw std::overflow_error("too many ECGEOM01 layers");
    const auto id = static_cast<LayerId>(order + 1);
    _layers.emplace(layer.packed(), id);
    return options.layers.emplace_back(GeometryLayerMetadata{.layer_id = id, .order = order, .name = info.name, .type = std::move(type)});
  };
  _physical.forEachRoutingLayer([&](auto id, uint32_t order, uint32_t, const auto& info, const TechRoutingLayer& layer) {
    auto& row = add(id, order, info, "routing");
    constexpr std::array directions{"unknown", "horizontal", "vertical", "diag45", "diag135"};
    row.direction = directions.at(static_cast<size_t>(layer.direction));
    row.width = layer.width;
    row.pitch_x = layer.pitch_x;
    row.pitch_y = layer.pitch_y;
    row.min_spacing = _physical.routingSpacing(id, layer.width);
    row.min_area = std::clamp<int64_t>(layer.area, 0, INT32_MAX);
  });
  _physical.forEachCutLayer([&](auto id, uint32_t order, const auto& info, const TechCutLayer& layer) {
    auto& row = add(id, order, info, "cut");
    row.width = layer.width;
    _physical.forEachCutSpacingRule(id, [&](auto, const TechCutSpacingRule& rule) {
      if (rule.spacing > 0 && (row.cut_spacing == 0 || rule.spacing < row.cut_spacing))
        row.cut_spacing = rule.spacing;
    });
  });
  _physical.forEachMastersliceLayer([&](auto id, uint32_t order, const auto& info, const auto&) { add(id, order, info, "masterslice"); });
  const auto& sequence = _physical.tech().layerSequence();
  const auto& registry = _physical.tech().techRegistry().registry();
  for (uint32_t order = 0; order < sequence.size(); ++order) {
    const auto layer = sequence[order];
    if (!_layers.contains(layer.packed())) {
      add(layer, order, _physical.layerInfo(layer), registry.all_of<TechImplantLayer>(layer.entity()) ? "implant" : "overlap");
    }
  }
  auto order = static_cast<uint32_t>(sequence.size());
  for (const auto entity : registry.view<const TechOverlapLayer>()) {
    const TechLayerId layer{entity};
    if (!_layers.contains(layer.packed()))
      add(layer, order++, _physical.layerInfo(layer), "overlap");
  }
  std::sort(options.layers.begin(), options.layers.end(), [](const auto& a, const auto& b) { return a.order < b.order; });
  _physical.forEachSite([&](auto, const LibrarySite& site) {
    constexpr std::array classes{"unknown", "CORE", "PAD", "CORNER", "VIRTUAL"};
    options.sites.push_back({site.name, classes.at(static_cast<size_t>(site.site_class)),
                             symmetry(site.symmetry_x, site.symmetry_y, site.symmetry_r90), "", site.width, site.height, site.overlap});
  });
  _physical.forEachMaster([&](auto id, const LibraryCellMaster& master) {
    const auto* obs = _physical.library().libraryRegistry().registry().try_get<LibraryMasterObs>(id.entity());
    options.masters.push_back({master.name, std::string(masterType(master.type)), master.site ? _physical.site(*master.site).name : "",
                               symmetry(master.symmetry_x, master.symmetry_y, master.symmetry_r90), master.origin_x, master.origin_y,
                               master.width, master.height, static_cast<uint32_t>(master.terms.size()),
                               obs ? static_cast<uint32_t>(obs->layer_clauses.size()) : 0});
  });
  _physical.forEachTechVia([&](auto, const TechViaMaster& via, const TechViaGeometry& geometry) {
    options.vias.push_back({.name = via.name,
                            .master_name = via.name,
                            .via_type = "fixed",
                            .bottom_layer = layerName(geometry.bottom_layer.layer()),
                            .cut_layer = layerName(geometry.cut_layer),
                            .top_layer = layerName(geometry.top_layer.layer()),
                            .is_default = bool(via.flags & TechViaMasterFlag::kDefault)});
  });
  _physical.forEachDesignVia(
      [&](auto, const DesignVia& via) { options.vias.push_back({.name = via.name, .master_name = via.name, .via_type = "design"}); });
}

void Snapshot::layout()
{
  const auto die = _physical.dieBounds();
  rectangle({}, die, {.type = OwnerType::kDie});
  if (hasCore())
    rectangle({}, _physical.coreBounds(), {.type = OwnerType::kCore});
  _physical.forEachRow([&](auto id, const DesignRow& row) {
    store.add_owner_name(OwnerType::kRow, id.packed(), row.name);
    rectangle({}, _physical.rowBounds(id), {.type = OwnerType::kRow, .owner_id = id.packed()});
  });
  const auto grids = [&](GeometryGridMetadata row, OwnerType type, TechLayerId layer) {
    const auto bounds = hasCore() ? _physical.coreBounds() : die;
    const bool x = row.direction == "x";
    for (uint32_t index = 0; index < row.count; ++index) {
      const auto coordinate = row.start + static_cast<int64_t>(index) * row.step;
      if (coordinate < INT32_MIN || coordinate > INT32_MAX)
        continue;
      const auto value = static_cast<int32_t>(coordinate);
      const LinePayload line{
          {x ? value : bounds.ll_x, x ? bounds.ll_y : value}, {x ? value : bounds.ur_x, x ? bounds.ur_y : value}, row.width};
      store.add_line(layerId(layer), line, {.type = type, .owner_id = row.index, .path0 = index});
    }
  };
  _physical.forEachTrackGrid([&](auto, const DesignTrackGrid& grid) {
    GeometryGridMetadata row{"track",
                             grid.axis == DesignAxis::kX ? "x" : "y",
                             static_cast<uint32_t>(options.grids.size()),
                             grid.start,
                             grid.step,
                             grid.track_count,
                             1,
                             {}};
    for (const auto layer : grid.layers) {
      row.layer_names.push_back(layerName(layer));
      grids(row, OwnerType::kTrackGrid, TechLayerId{layer.entity()});
    }
    options.grids.push_back(std::move(row));
  });
  _physical.forEachGCellGrid([&](auto, const DesignGCellGrid& grid) {
    GeometryGridMetadata row{"gcell",
                             grid.axis == DesignAxis::kX ? "x" : "y",
                             static_cast<uint32_t>(options.grids.size()),
                             grid.start,
                             grid.step,
                             grid.line_count,
                             1,
                             {}};
    grids(row, OwnerType::kGCellGrid, {});
    options.grids.push_back(std::move(row));
  });
  const auto& design = _physical.design();
  const auto& constraints = design.constraintStorage();
  const auto& geometry = design.geometryRegistry();
  for (const auto id : constraints.regions()) {
    const auto& region = constraints.region(id);
    store.add_owner_name(OwnerType::kRegion, id.packed(), region.name);
    for (auto shape : region.rectangles) {
      rectangle({}, geometry.get<GeometryRectangle>(shape).rectangle, {.type = OwnerType::kRegion, .owner_id = id.packed()});
    }
  }
  for (const auto id : constraints.groups()) {
    const auto& group = constraints.group(id);
    GeometryGroupMetadata row{
        group.name, group.region ? constraints.region(group.region).name : "", static_cast<uint32_t>(group.instances.size()), {}};
    for (const auto instance : group.instances)
      row.instance_names.push_back(_physical.instance(instance).name);
    std::sort(row.instance_names.begin(), row.instance_names.end());
    options.groups.push_back(std::move(row));
  }
  for (const auto id : constraints.blockages()) {
    const auto& blockage = constraints.blockage(id);
    const OwnerRef owner{.type = OwnerType::kBlockage, .owner_id = id.packed()};
    for (auto shape : blockage.rectangles)
      rectangle(TechLayerId{blockage.layer.entity()}, geometry.get<GeometryRectangle>(shape).rectangle, owner);
    for (auto shape : blockage.polygons)
      polygon(TechLayerId{blockage.layer.entity()}, geometry.get<GeometryPolygon>(shape).points, owner);
  }
  if (const auto* extensions = design.designRegistry().registry().try_get<DefFloorplanExtensions>(design.rootId().entity())) {
    uint32_t index = 0;
    for (const auto& slot : extensions->slots) {
      const OwnerRef owner{.type = OwnerType::kSlot, .owner_id = index++};
      for (const auto rect : slot.rectangles)
        rectangle(slot.layer, rect, owner);
      for (const auto& points : slot.polygons)
        polygon(slot.layer, points, owner);
    }
    for (const auto& fill : extensions->polygon_fills) {
      const OwnerRef owner{.type = OwnerType::kFill, .owner_id = index++};
      for (const auto& points : fill.geometry.polygons)
        polygon(fill.layer, points, owner);
    }
    for (const auto& fill : extensions->via_fills) {
      const OwnerRef owner{.type = OwnerType::kFill, .owner_id = index++};
      for (const auto origin : fill.origins)
        via(fill.tech_via, fill.design_via, origin, DesignOrientation::kN, owner);
    }
  }
  for (const auto id : design.fillStorage().fills()) {
    const auto& fill = design.fillStorage().fill(id);
    for (auto shape : fill.rectangles) {
      rectangle(fill.layer, geometry.get<GeometryRectangle>(shape).rectangle, {.type = OwnerType::kFill, .owner_id = id.packed()});
    }
  }
}

void Snapshot::instances()
{
  uint32_t instance_index = 0;
  _physical.forEachInstance([&](auto id, const DesignInstance& instance, std::span<const DesignInstanceTermId> terms) {
    const uint32_t path = instance_index++;
    const auto bounds = placedInstanceBounds(_physical.library().libraryRegistry(), instance);
    if (!bounds)
      return;
    const auto& master = _physical.master(instance.master);
    OwnerRef owner{.type = OwnerType::kInstanceBBox, .owner_id = id.packed(), .path0 = path};
    owner.name_id = store.add_local_name("master:" + master.name + (master.site ? " site:" + _physical.site(*master.site).name : ""));
    store.add_owner_name(owner.type, owner.owner_id, instance.name);
    rectangle({}, *bounds, owner);
    if (instance.flags & DesignInstanceFlag::kHasHalo) {
      auto halo = owner;
      halo.type = OwnerType::kInstanceHalo;
      store.add_owner_name(halo.type, halo.owner_id, instance.name);
      rectangle({}, bounds->enlarged(instance.halo.left, instance.halo.bottom, instance.halo.right, instance.halo.top), halo);
    }
    auto obstruction = owner;
    obstruction.type = OwnerType::kObs;
    store.add_owner_name(obstruction.type, obstruction.owner_id, instance.name);
    _physical.forEachPlacedMasterObstructionGeometry(id, shapes(obstruction));
    uint32_t pin_index = 0;
    for (const auto term : terms) {
      const auto& pin = _physical.instanceTerm(term);
      OwnerRef pin_owner{.type = OwnerType::kInstancePinPortShape,
                         .owner_id = term.packed(),
                         .path0 = path,
                         .path1 = pin_index++,
                         .name_id = owner.name_id};
      store.add_owner_name(pin_owner.type, pin_owner.owner_id, _physical.masterTerm(pin.master_term).name);
      _physical.forEachPlacedInstancePinGeometry(term, shapes(pin_owner));
    }
  });
  _physical.forEachBlockTerm([&](auto id, const DesignBlockTerm& term) {
    const OwnerRef owner{.type = OwnerType::kIoPinPortShape, .owner_id = id.packed()};
    store.add_owner_name(owner.type, owner.owner_id, term.name);
    _physical.forEachIoPinGeometry(id, shapes(owner));
  });
}

void Snapshot::nets()
{
  const auto emit = [&](DesignNetId id, const DesignNet& net, OwnerType type) {
    const auto kind = std::string(netKind(net.use));
    if (type == OwnerType::kNetWireSegment) {
      options.nets.push_back({net.name, kind});
      _physical.forEachNetPin(
          id,
          {[&](auto, const auto&, const DesignInstance& instance, const LibraryMasterTerm& term) {
             options.connectivity.push_back({net.name, kind, "instance", instance.name, term.name, _physical.master(instance.master).name});
           },
           [&](auto, const DesignIoPin& pin) {
             options.connectivity.push_back({net.name, kind, "io", "", pin.name, ""});
           }});
    }
    OwnerRef owner{.type = type, .owner_id = id.packed()};
    auto via_owner = viaOwner(owner);
    store.add_owner_name(owner.type, owner.owner_id, net.name);
    store.add_owner_name(via_owner.type, via_owner.owner_id, net.name);
    _physical.forEachNetWireShape(id, [&](auto, const auto&, auto shape_id, const DesignRouteShape& shape, const auto*) {
      owner.path0 = shape.source_path;
      ++owner.path1;
      if (const auto* item = std::get_if<DesignRouteVia>(&shape.geometry)) {
        via_owner.path0 = owner.path0;
        via_owner.path1 = owner.path1;
        for (uint32_t row = 0; row < item->via.rows; ++row) {
          for (uint32_t col = 0; col < item->via.columns; ++col) {
            const Point origin{static_cast<int32_t>(item->origin.position.x + int64_t{col} * item->via.step_x),
                               static_cast<int32_t>(item->origin.position.y + int64_t{row} * item->via.step_y)};
            via(item->via.tech_via, item->via.design_via, origin, item->via.orientation, via_owner);
          }
        }
      } else if (!std::holds_alternative<DesignRoutePoint>(shape.geometry)) {
        rectangle(TechLayerId{shape.layer.entity()}, _physical.routeShapeBounds(shape_id), owner);
      }
    });
    _physical.forEachNetGeometry(id, {[&](const auto& shape) { rectangle(TechLayerId{shape.layer.entity()}, shape.rectangle, owner); },
                                      [&](const auto& shape) { polygon(TechLayerId{shape.layer.entity()}, shape.points, owner); },
                                      [&](const auto& shape) {
                                        for (const auto origin : shape.origins)
                                          via(shape.tech_via, shape.design_via, origin, shape.orientation, via_owner);
                                      }});
  };
  _physical.forEachRegularNet([&](auto id, const auto& net) { emit(id, net, OwnerType::kNetWireSegment); });
  _physical.forEachSpecialNet([&](auto id, const auto& net) { emit(id, net, OwnerType::kSpecialWireSegment); });
  std::sort(options.nets.begin(), options.nets.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
  std::sort(options.connectivity.begin(), options.connectivity.end(), [](const auto& a, const auto& b) {
    return std::tie(a.net_name, a.endpoint_type, a.instance_name, a.pin_name)
           < std::tie(b.net_name, b.endpoint_type, b.instance_name, b.pin_name);
  });
}

void renderThumbnail(const Snapshot& snapshot, const PhysicalDesignService& physical, const std::filesystem::path& path)
{
  const auto bounds = [](Rect rect) -> ThumbnailRenderer::Bounds { return {rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y}; };
  constexpr std::array<ThumbnailRenderer::Color, 7> palette{{{90, 175, 255, 180},
                                                             {250, 167, 76, 180},
                                                             {227, 109, 151, 180},
                                                             {112, 212, 161, 180},
                                                             {200, 157, 239, 180},
                                                             {243, 219, 117, 180},
                                                             {117, 223, 230, 180}}};
  std::vector<ThumbnailRenderer::Rectangle> shapes;
  for (const auto& record : snapshot.store.records()) {
    if (record.layer_id == 0 || record.kind != ShapeKind::kRect)
      continue;
    const auto& box = record.bbox;
    shapes.push_back({{box.lx, box.ly, box.hx, box.hy}, palette[(record.layer_id - 1) % palette.size()]});
  }
  const bool has_core = physical.hasCoreArea() || physical.design().floorplanStorage().rowCount() != 0;
  const auto core = has_core ? std::optional{bounds(physical.coreBounds())} : std::nullopt;
  const auto png = ThumbnailRenderer::render(bounds(physical.dieBounds()), core, shapes, {});
  if (!path.parent_path().empty())
    std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary);
  output.exceptions(std::ios::failbit | std::ios::badbit);
  output.write(reinterpret_cast<const char*>(png.data()), png.size());
  output.close();
}

}  // namespace

std::filesystem::path EccdbLegacyViewExporter::write(const ChipSession& session, const std::filesystem::path& output_dir,
                                                     const LegacyViewOptions& options)
{
  const auto freeze = session.design().freezeReads();
  const PhysicalDesignService physical(session.context());
  if (output_dir.empty() || !physical.hasDesignInfo() || !physical.hasDieArea()) {
    throw std::invalid_argument("legacy view export requires an output directory and a design die");
  }
  Snapshot snapshot(session, output_dir);
  if (options.include_drc) {
    auto& distribution = snapshot.options.drc.emplace();
    if (const auto* pack = session.findPack<SignoffDrcPack>()) {
      std::vector<std::string_view> nets;
      const auto& netlist = session.design().netlistStorage();
      const auto append = [&](const std::vector<DesignNetId>& ids) {
        for (const auto id : ids)
          nets.push_back(netlist.net(id).name);
      };
      append(netlist.regularNets());
      append(netlist.specialNets());
      for (const auto& violation : pack->violations) {
        auto& entries
            = distribution[std::string(session.symbols().view(violation.type))][std::string(session.symbols().view(violation.layer))];
        auto& record = entries.emplace_back();
        record.bbox = legacyRect(violation.bounds);
        record.required_size = violation.required_size;
        for (const auto index : violation.net_indices) {
          record.nets.emplace_back(index >= 0 && static_cast<size_t>(index) < nets.size() ? nets[index] : "obs");
        }
      }
    }
  }
  if (options.include_clock_tree) {
    const auto* pack = session.findPack<ClockTreePack>();
    if (pack == nullptr || (pack->nodes.empty() && pack->meta.status == static_cast<uint16_t>(ClockTreeStatus::kUnavailable))) {
      const auto topology = clockTopology(physical, pack);
      snapshot.options.clock_tree = clockSnapshot(topology, snapshot.store);
    } else {
      snapshot.options.clock_tree = clockSnapshot(*pack, snapshot.store);
    }
  }
  if (options.render_thumbnail) {
    renderThumbnail(snapshot, physical, options.thumbnail_path.empty() ? output_dir / "thumbnail.png" : options.thumbnail_path);
  }
  const auto result = legacy_view::GeometrySnapshotWriter{}.write(snapshot.store, snapshot.options);
  if (!result.ok)
    throw std::runtime_error("failed to publish ECGEOM01 snapshot: " + output_dir.string());
  return result.manifest_path;
}

}  // namespace eccdb

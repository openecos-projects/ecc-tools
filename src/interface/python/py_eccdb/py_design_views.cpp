// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <pybind11/stl.h>

#include <algorithm>
#include <charconv>
#include <map>
#include <ranges>
#include <set>
#include <string_view>
#include <vector>

#include "binary/v3/ChunkData.h"
#include "bindings.h"
#include "connectivity/ConnectivityService.h"
#include "instance/InstanceService.h"
#include "ClockTreePackBuilder.h"
#include "session/SignoffDrcPack.h"

namespace python_interface::sdk {
using namespace eccdb;
using namespace py::literals;

namespace {

template <typename Tag>
struct DomainView
{
  std::shared_ptr<Database> db;
  const DesignStore& design() const { return db->session().design(); }
};

using Netlist = DomainView<struct NetlistTag>;
using Floorplan = DomainView<struct FloorplanTag>;
using Routing = DomainView<struct RoutingTag>;
using Constraints = DomainView<struct ConstraintsTag>;
using Packs = DomainView<struct PacksTag>;

template <typename Id>
py::object optionalId(Id id)
{
  if (!id)
    return py::none();
  return py::int_(id.packed());
}

template <typename Id>
py::list packed(const auto& ids)
{
  py::list result;
  for (const Id id : ids)
    result.append(id.packed());
  return result;
}

py::dict instanceInfo(const DesignNetlistStorage& store, DesignInstanceId id)
{
  const auto& item = store.instance(id);
  return py::dict("id"_a = id.packed(), "name"_a = item.name, "master_id"_a = item.master.packed(), "origin"_a = item.origin,
                  "orient"_a = item.orientation, "status"_a = item.placement_status);
}

py::dict netInfo(const DesignNetlistStorage& store, DesignNetId id)
{
  return py::dict("id"_a = id.packed(), "name"_a = store.net(id).name, "special"_a = store.isSpecialNet(id),
                  "instance_terms"_a = packed<DesignInstanceTermId>(store.resolvedInstanceTerms(id)),
                  "block_terms"_a = packed<DesignBlockTermId>(store.blockTerms(id)));
}

// A port and its upstream wire can share a name across a buffer. Give
// Sizer the same physical alias in its private DEF and Verilog inputs.
std::map<std::string, std::string> renameDetachedOutputNets(const Netlist& view)
{
  auto& context = view.db->context();
  const auto write = context.writeGuard();
  const auto& store = view.design().netlistStorage();
  ConnectivityService connectivity(context);
  // DEF defaults an omitted USE to SIGNAL, but the importer preserves the
  // omission as kNone so round trips do not add attributes to the source.
  const auto signal_use = [](DesignSignalUse use) { return use == DesignSignalUse::kSignal || use == DesignSignalUse::kNone; };
  const auto signal = [&](DesignNetId net) {
    if (!net || store.isSpecialNet(net))
      return false;
    const auto& wire = store.net(net);
    return !(wire.flags & DesignNetFlag::kMustJoin) && signal_use(wire.use);
  };
  const auto output = [&](DesignBlockTermId id) {
    const auto& port = store.blockTerm(id);
    return port.direction == DesignBlockTermDirection::kOutput && signal_use(port.use) && !port.special_net
           && !(port.flags & DesignBlockTermFlag::kSpecial);
  };

  // A scalar alias matching a vector's base would make the Verilog writer
  // export individual escaped bits instead of the original bus.
  const auto& global = view.design().globalStorage();
  const auto delimiters = global.hasInfo() ? std::string_view(global.info().bus_bit_characters) : "[]";
  std::set<std::string> bus_names;
  const auto reserve_bus = [&](std::string_view name) {
    if (!name.starts_with("__ecc_net_") || delimiters.size() != 2 || name.back() != delimiters.back())
      return;
    const auto start = name.rfind(delimiters.front());
    if (start == std::string_view::npos || start + 2 >= name.size())
      return;
    const auto number = name.substr(start + 1, name.size() - start - 2);
    int index = 0;
    const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), index);
    if (error == std::errc{} && end == number.data() + number.size() && std::to_string(index) == number)
      bus_names.emplace(name.substr(0, start));
  };
  store.forEachBlockTerm([&](auto, const DesignBlockTerm& port) { reserve_bus(port.name); });

  std::vector<DesignNetId> pending;
  store.forEachRegularNet([&](DesignNetId net, const DesignNet& wire) {
    reserve_bus(wire.name);
    const auto id = store.findBlockTerm(wire.name);
    if (!id || !output(id) || !signal(net))
      return;
    const auto& port = store.blockTerm(id);
    if (net == port.net || !signal(port.net))
      return;
    const auto ports = store.blockTerms(net);
    // Multiple outputs on the same wire are legal. Only a port on a
    // different net conflicts with the wire's name in flat Verilog.
    if (!std::ranges::all_of(ports, output))
      return;
    pending.push_back(net);
  });

  // EnTT visits nets in reverse DEF order. Match iDB's numbering in DEF
  // order, independent of port order, and reserve all three namespaces.
  std::map<std::string, std::string> renamed;
  std::size_t next = 0;
  for (const auto net : std::views::reverse(pending)) {
    std::string name;
    do {
      name = "__ecc_net_" + std::to_string(next++);
    } while (store.findNet(name) || store.findBlockTerm(name) || store.findInstance(name) || bus_names.contains(name));
    renamed.emplace(store.net(net).name, name);
    connectivity.renameNet(net, std::move(name));
  }
  return renamed;
}

DesignInstanceTermId pin(const DesignNetlistStorage& store, uint64_t instance, const std::string& name)
{
  const auto id = store.findInstanceTerm(checkedId<DesignInstanceId>(store, instance), name);
  if (!id)
    throw py::key_error(name);
  return id;
}

template <typename Native>
uint64_t count(Database& db, uint64_t v3::DesignGlobalPod::* field, Native get)
{
  db.checkAccess();
  if (const auto* chunk = findChunk(db, v3::BinaryV3ChunkType::kDesignGlobalPod)) {
    return v3::detail::ChunkView(chunk->bytes).at<v3::DesignGlobalPod>().*field;
  }
  return get(std::as_const(db.session()).design());
}

std::optional<uint64_t> findInstanceId(const Netlist& view, std::string_view name)
{
  view.db->checkAccess();
  if (const auto* chunk = findChunk(*view.db, v3::BinaryV3ChunkType::kDesignInstancesPod)) {
    const v3::detail::ChunkView table(chunk->bytes);
    for (const auto& row : table.table<v3::InstancePod>(table.at<v3::InstanceTableHeader>().records)) {
      if (archiveSymbol(*view.db, row.name_sym) == name)
        return row.id;
    }
    return std::nullopt;
  }
  const auto id = view.design().netlistStorage().findInstance(name);
  if (!id)
    return std::nullopt;
  return id.packed();
}

std::optional<uint64_t> findNetId(const Netlist& view, std::string_view name)
{
  view.db->checkAccess();
  if (const auto* chunk = findChunk(*view.db, v3::BinaryV3ChunkType::kDesignNetlistCsrPod)) {
    const v3::detail::ChunkView table(chunk->bytes);
    std::optional<uint64_t> special;
    for (const auto& row : table.table<v3::NetPod>(table.at<v3::NetlistCsrHeader>().nets)) {
      if (archiveSymbol(*view.db, row.name_sym) != name)
        continue;
      if (!row.special)
        return row.id;
      special = row.id;
    }
    return special;
  }
  const auto id = view.design().netlistStorage().findNet(name);
  if (!id)
    return std::nullopt;
  return id.packed();
}

std::optional<Rect> bounds(const Floorplan& view, bool core)
{
  view.db->checkAccess();
  if (const auto* chunk = findChunk(*view.db, v3::BinaryV3ChunkType::kDesignGlobalPod)) {
    const auto global = v3::detail::ChunkView(chunk->bytes).at<v3::DesignGlobalPod>();
    const auto value = v3::detail::rect(core ? global.core_bbox : global.die_bbox);
    if (value.hasArea())
      return value;
    return std::nullopt;
  }
  const auto& design = view.design();
  if (core && design.floorplanStorage().hasCoreArea())
    return design.floorplanStorage().coreBounds();
  if (!core && design.globalStorage().hasDieArea())
    return design.globalStorage().dieBounds();
  return std::nullopt;
}

SignoffDrcPack& drcPack(ChipSession& session)
{
  if (auto* pack = session.findPack<SignoffDrcPack>())
    return *pack;
  auto created = std::make_unique<SignoffDrcPack>();
  auto* data = created.get();
  session.attachPack(std::move(created));
  return *data;
}

SignoffDrcViolation makeViolation(ChipSession& chip, Rect box, std::string_view type, std::string_view layer, std::vector<int32_t> nets,
                                  int32_t required, bool routing)
{
  SignoffDrcViolation row;
  row.bounds = box;
  row.type = chip.symbols().intern(type);
  row.layer = chip.symbols().intern(layer);
  row.net_indices = std::move(nets);
  row.required_size = required;
  row.is_routing = routing;
  return row;
}

}  // namespace

void bindDesignViews(py::module_& module, DatabaseClass& db)
{
  py::class_<Netlist>(module, "Netlist")
      .def("find_instance_id", findInstanceId, "name"_a)
      .def("find_net_id", findNetId, "name"_a)
      .def("rename_detached_output_nets", renameDetachedOutputNets)
      .def("instance_count",
           [](const Netlist& view) {
             return count(*view.db, &v3::DesignGlobalPod::instance_count,
                          [](const DesignStore& d) { return d.netlistStorage().instanceCount(); });
           })
      .def("net_count",
           [](const Netlist& view) {
             return count(*view.db, &v3::DesignGlobalPod::net_count, [](const DesignStore& d) { return d.netlistStorage().netCount(); });
           })
      .def("instances",
           [](const Netlist& view) {
             const auto& store = view.design().netlistStorage();
             py::list result;
             store.forEachInstance([&](DesignInstanceId id, const DesignInstance&, auto) { result.append(instanceInfo(store, id)); });
             return result;
           })
      .def(
          "find_instance",
          [](const Netlist& view, const std::string& name) -> py::object {
            const auto& store = view.design().netlistStorage();
            const auto id = store.findInstance(name);
            if (!id)
              return py::none();
            return instanceInfo(store, id);
          },
          "name"_a)
      .def(
          "create_instance",
          [](const Netlist& view, const std::string& name, uint64_t master) {
            auto& session = view.db->session();
            const auto& masters = session.library().cellMasterStorage();
            return InstanceService(session.context())
                .create({.name = name, .master = checkedId<LibraryCellMasterId>(masters, master)})
                .packed();
          },
          "name"_a, "master_id"_a)
      .def(
          "replace_instance_master",
          [](const Netlist& view, const std::string& name, const std::string& new_master, bool preserve_pins) {
            auto& session = view.db->session();
            const auto instance = session.design().netlistStorage().findInstance(name);
            const auto master = session.library().cellMasterStorage().findCellMaster(new_master);
            if (!instance || !master) return false;
            InstanceService(session.context()).replaceMaster(instance, master, preserve_pins);
            return true;
          },
          "inst_name"_a, "new_master"_a, "preserve_pins"_a = true)
      .def(
          "place_instance",
          [](const Netlist& view, uint64_t instance, Point origin, DesignOrientation orient, DesignPlacementStatus status) {
            const auto id = checkedId<DesignInstanceId>(view.design().netlistStorage(), instance);
            InstanceService(view.db->context()).place(id, origin, orient, status);
          },
          "instance_id"_a, "origin"_a, "orient"_a = DesignOrientation::kN, "status"_a = DesignPlacementStatus::kPlaced)
      .def(
          "destroy_instance",
          [](const Netlist& view, uint64_t instance) {
            const auto id = checkedId<DesignInstanceId>(view.design().netlistStorage(), instance);
            return InstanceService(view.db->context()).destroy(id);
          },
          "instance_id"_a)
      .def("nets",
           [](const Netlist& view) {
             const auto& store = view.design().netlistStorage();
             py::list result;
             for (const auto id : store.nets())
               result.append(netInfo(store, id));
             return result;
           })
      .def(
          "find_net",
          [](const Netlist& view, const std::string& name) -> py::object {
            const auto& store = view.design().netlistStorage();
            const auto id = store.findNet(name);
            if (!id)
              return py::none();
            return netInfo(store, id);
          },
          "name"_a)
      .def(
          "mark_clock_net",
          [](const Netlist& view, const std::string& name) {
            const auto& store = view.design().netlistStorage();
            const auto id = store.findNet(name);
            if (!id) return false;
            auto properties = store.net(id);
            properties.use = DesignSignalUse::kClock;
            ConnectivityService(view.db->context()).setNetProperties(id, std::move(properties));
            return true;
          },
          "name"_a)
      .def(
          "create_net",
          [](const Netlist& view, const std::string& name, bool special) {
            return ConnectivityService(view.db->context()).createNet({.name = name}, special).packed();
          },
          "name"_a, "special"_a = false)
      .def(
          "destroy_net",
          [](const Netlist& view, uint64_t net) {
            const auto id = checkedId<DesignNetId>(view.design().netlistStorage(), net);
            return ConnectivityService(view.db->context()).deleteNet(id);
          },
          "net_id"_a)
      .def(
          "connect_pin",
          [](const Netlist& view, uint64_t instance, const std::string& name, uint64_t net) {
            const auto& store = view.design().netlistStorage();
            ConnectivityService(view.db->context()).connect(pin(store, instance, name), checkedId<DesignNetId>(store, net));
          },
          "instance_id"_a, "pin_name"_a, "net_id"_a)
      .def(
          "disconnect_pin",
          [](const Netlist& view, uint64_t instance, const std::string& name, std::optional<uint64_t> net) {
            const auto& store = view.design().netlistStorage();
            const auto id = pin(store, instance, name);
            ConnectivityService connectivity(view.db->context());
            if (net)
              connectivity.disconnect(id, checkedId<DesignNetId>(store, *net));
            else
              connectivity.disconnect(id);
          },
          "instance_id"_a, "pin_name"_a, "net_id"_a = std::nullopt)
      .def("block_terms", [](const Netlist& view) {
        const auto& store = view.design().netlistStorage();
        py::list result;
        for (const auto id : store.blockTerms()) {
          const auto& item = store.blockTerm(id);
          result.append(py::dict("id"_a = id.packed(), "name"_a = item.name, "pins"_a = packed<DesignBlockPinId>(store.blockPins(id))));
        }
        return result;
      });

  py::class_<Floorplan>(module, "Floorplan")
      .def_property_readonly("die_bounds", [](const Floorplan& view) { return bounds(view, false); })
      .def_property_readonly("core_bounds", [](const Floorplan& view) { return bounds(view, true); })
      .def("rows", [](const Floorplan& view) {
        const auto& floorplan = view.design().floorplanStorage();
        py::list result;
        for (const auto id : floorplan.rows()) {
          const auto& row = floorplan.row(id);
          result.append(py::dict("id"_a = id.packed(), "name"_a = row.name, "site_id"_a = row.site.packed(), "origin"_a = row.origin,
                                 "bounds"_a = floorplan.rowBounds(id), "orient"_a = row.orientation));
        }
        return result;
      });

  py::class_<Routing>(module, "Routing")
      .def("wires",
           [](const Routing& view) {
             const auto& routing = view.design().routingStorage();
             py::list result;
             for (const auto id : routing.wires()) {
               const auto& wire = routing.wire(id);
               result.append(py::dict("id"_a = id.packed(), "net_id"_a = wire.net.packed(), "status"_a = static_cast<int>(wire.status)));
             }
             return result;
           })
      .def("compact_wire_counts", [](const Routing& view) {
        const auto& routing = view.design().routingStorage();
        std::array<uint64_t, 4> counts{};
        for (const auto id : routing.wires()) {
          const auto& wire = routing.wire(id);
          for (uint32_t i = 0; i < wire.order.size(); ++i) {
            if (!wire.deleted(i))
              ++counts[static_cast<std::size_t>(wireOrderKind(wire.order[i]))];
          }
        }
        return py::dict("segments"_a = counts[0], "vias"_a = counts[1], "patches"_a = counts[2], "points"_a = counts[3]);
      });

  py::class_<Constraints>(module, "Constraints")
      .def("blockages",
           [](const Constraints& view) {
             const auto& design = view.design();
             const auto& storage = design.constraintStorage();
             py::list result;
             for (const auto id : storage.blockages()) {
               const auto& b = storage.blockage(id);
               py::list polygons;
               for (const auto& polygon : b.geometry.polygons) polygons.append(py::cast(polygon.points));
               result.append(py::dict("id"_a = id.packed(), "kind"_a = static_cast<uint8_t>(b.kind), "flags"_a = b.flags,
                                      "layer_id"_a = optionalId(b.layer), "rectangles"_a = b.geometry.rects,
                                      "polygons"_a = std::move(polygons)));
             }
             return result;
           })
      .def("regions", [](const Constraints& view) {
        const auto& design = view.design();
        const auto& storage = design.constraintStorage();
        py::list result;
        for (const auto id : storage.regions()) {
          const auto& region = storage.region(id);
          result.append(py::dict("id"_a = id.packed(), "name"_a = region.name, "type"_a = static_cast<uint8_t>(region.type),
                                 "rectangles"_a = region.rectangles));
        }
        return result;
      });

  py::class_<Packs>(module, "Packs")
      .def("drc_violations",
           [](const Packs& view) {
             const auto& chip = view.db->session();
             const auto* pack = chip.findPack<SignoffDrcPack>();
             py::list result;
             if (pack) {
               for (const auto& row : pack->violations) {
                 result.append(py::dict("bounds"_a = row.bounds, "type"_a = chip.symbols().view(row.type),
                                        "layer"_a = chip.symbols().view(row.layer), "net_indices"_a = row.net_indices,
                                        "required_size"_a = row.required_size, "is_routing"_a = row.is_routing));
               }
             }
             return result;
           })
      .def(
          "add_drc_violation",
          [](const Packs& view, Rect bounds, std::string_view type, std::string_view layer, std::vector<int32_t> nets, int32_t required,
             bool routing) {
            auto& session = view.db->session();
            auto row = makeViolation(session, bounds, type, layer, std::move(nets), required, routing);
            auto& pack = drcPack(session);
            pack.violations.push_back(std::move(row));
            pack.markChanged();
            view.db->changed();
            return pack.violations.size() - 1;
          },
          "bounds"_a, "type"_a, "layer"_a, "net_indices"_a = py::tuple(), "required_size"_a = 0, "is_routing"_a = true)
      .def(
          "update_drc_violation",
          [](const Packs& view, std::size_t index, Rect bounds, std::string_view type, std::string_view layer, std::vector<int32_t> nets,
             int32_t required, bool routing) {
            auto& session = view.db->session();
            auto* pack = session.findPack<SignoffDrcPack>();
            if (!pack || index >= pack->violations.size())
              throw py::index_error("unknown DRC violation");
            pack->violations[index] = makeViolation(session, bounds, type, layer, std::move(nets), required, routing);
            pack->markChanged();
            view.db->changed();
          },
          "index"_a, "bounds"_a, "type"_a, "layer"_a, "net_indices"_a = py::tuple(), "required_size"_a = 0, "is_routing"_a = true)
      .def(
          "delete_drc_violation",
          [](const Packs& view, std::size_t index) {
            auto* pack = view.db->session().findPack<SignoffDrcPack>();
            if (!pack || index >= pack->violations.size())
              throw py::index_error("unknown DRC violation");
            pack->violations.erase(pack->violations.begin() + index);
            pack->markChanged();
            view.db->changed();
          },
          "index"_a)
      .def(
          "clear_drc_violations",
          [](const Packs& view, bool detach) {
            auto& session = view.db->session();
            if (detach) {
              if (session.removePack(SignoffDrcPack::kKind))
                view.db->changed();
              return;
            }
            const auto* existing = session.findPack<SignoffDrcPack>();
            if (existing && existing->violations.empty())
              return;
            drcPack(session).clear();
            view.db->changed();
          },
          "detach"_a = false)
      .def(
          "capture_clock_tree_topology",
          [](const Packs& view, std::string_view stage) {
            auto pack = ecc::scripting::buildTopologyClockTreePack(view.db->context(), ecc::scripting::parseClockTreeStage(stage));
            view.db->session().attachPack(std::move(pack));
            view.db->changed();
          },
          "stage"_a = "post_floorplan")
      .def("clear_clock_tree",
           [](const Packs& view) {
             if (view.db->session().removePack(DomainPackKind::kClockTree))
               view.db->changed();
           })
      .def("clock_tree_summary", [](const Packs& view) -> py::object {
        const auto* pack = view.db->session().findPack<ClockTreePack>();
        if (!pack)
          return py::none();
        const auto& meta = pack->meta;
        const auto text = [&](uint32_t offset, uint32_t size) { return pack->strings.substr(offset, size); };
        return py::dict("schema_version"_a = meta.schema_version, "dbu_per_micron"_a = meta.dbu_per_micron, "stage"_a = meta.stage,
                        "status"_a = meta.status, "analysis_source"_a = meta.analysis_source, "flags"_a = meta.flags,
                        "clocks"_a = pack->clocks.size(), "roots"_a = pack->roots.size(), "nodes"_a = pack->nodes.size(),
                        "edges"_a = pack->edges.size(), "timings"_a = pack->timing.size(), "temperature_c"_a = meta.temperature_c,
                        "rc_corner"_a = text(meta.rc_corner_offset, meta.rc_corner_size),
                        "liberty_corner"_a = text(meta.liberty_corner_offset, meta.liberty_corner_size),
                        "diagnostics"_a = text(meta.diagnostics_offset, meta.diagnostics_size));
      });

  db.def_property_readonly("netlist", [](std::shared_ptr<Database> database) { return Netlist{std::move(database)}; })
      .def_property_readonly("floorplan", [](std::shared_ptr<Database> database) { return Floorplan{std::move(database)}; })
      .def_property_readonly("routing", [](std::shared_ptr<Database> database) { return Routing{std::move(database)}; })
      .def_property_readonly("constraints", [](std::shared_ptr<Database> database) { return Constraints{std::move(database)}; })
      .def_property_readonly("packs", [](std::shared_ptr<Database> database) { return Packs{std::move(database)}; });
}

}  // namespace python_interface::sdk

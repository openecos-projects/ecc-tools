// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "tech/via_master/ViaArrayGeometry.h"
#include "FPInterfaceEccdb.h"

#include "FPInterface.hpp"
#include "FPInterfaceEccdbDetail.h"
#include "FPInterfaceEccdbGeometry.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "DataManager.hpp"
#include "IOCellPlacer.hpp"
#include "IOPadSource.hpp"
#include "Logger.hpp"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/netlist/storage/DesignNetlistStorage.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/via/ViaComponents.h"
#include "library/LibraryStore.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_port/model/MasterPortComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/constraint/ConstraintService.h"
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
eccdb::TechRoutingLayerId requireRoutingLayer(const eccdb::PhysicalDesignService& physical, std::string_view name)
{
  const auto generic = physical.tech().findLayer(name);
  const auto layer = eccdb::TechRoutingLayerId{generic.entity()};
  if (!generic || physical.layerKind(generic) != eccdb::GeometryLayerKind::kRouting) {
    throw std::invalid_argument("iFP native adapter requires a known routing layer: " + std::string{name});
  }
  return layer;
}
}  // namespace eccdb_detail

namespace {
using eccdb_detail::requireRoutingLayer;
using eccdb_detail::isMacro;
using eccdb_detail::toSignalUse;

eccdb::DesignOrientation toDesignOrientation(PlacementOrientation orientation)
{
  switch (orientation) {
    case PlacementOrientation::kN:
      return eccdb::DesignOrientation::kN;
    case PlacementOrientation::kS:
      return eccdb::DesignOrientation::kS;
    case PlacementOrientation::kE:
      return eccdb::DesignOrientation::kE;
    case PlacementOrientation::kW:
      return eccdb::DesignOrientation::kW;
    case PlacementOrientation::kFN:
      return eccdb::DesignOrientation::kFN;
    case PlacementOrientation::kFS:
      return eccdb::DesignOrientation::kFS;
    case PlacementOrientation::kFE:
      return eccdb::DesignOrientation::kFE;
    case PlacementOrientation::kFW:
      return eccdb::DesignOrientation::kFW;
    case PlacementOrientation::kNone:
      return eccdb::DesignOrientation::kN;
  }
  return eccdb::DesignOrientation::kN;
}

bool hasArea(const PlanarRect& rect) noexcept
{
  return rect.get_ur_x() > rect.get_ll_x() && rect.get_ur_y() > rect.get_ll_y();
}

eccdb::Rect toRect(const PlanarRect& rect)
{
  return {.ll_x = rect.get_ll_x(), .ll_y = rect.get_ll_y(), .ur_x = rect.get_ur_x(), .ur_y = rect.get_ur_y()};
}

std::vector<eccdb::Point> rectangleBoundary(const PlanarRect& rect)
{
  if (!hasArea(rect)) {
    throw std::invalid_argument("iFP native floorplan output requires an area rectangle");
  }
  return {{rect.get_ll_x(), rect.get_ll_y()}, {rect.get_ur_x(), rect.get_ll_y()},
          {rect.get_ur_x(), rect.get_ur_y()}, {rect.get_ll_x(), rect.get_ur_y()}};
}

eccdb::DesignPlacementStatus placementStatus(const Instance& instance, bool macro)
{
  if (instance.get_cover()) {
    return eccdb::DesignPlacementStatus::kCover;
  }
  if (instance.get_fixed() || macro) {
    return eccdb::DesignPlacementStatus::kFixed;
  }
  return instance.get_placed() ? eccdb::DesignPlacementStatus::kPlaced : eccdb::DesignPlacementStatus::kUnplaced;
}

eccdb::DesignPlacementStatus placementStatus(const IOPin& pin)
{
  if (pin.get_fixed()) {
    return eccdb::DesignPlacementStatus::kFixed;
  }
  return pin.get_placed() ? eccdb::DesignPlacementStatus::kPlaced : eccdb::DesignPlacementStatus::kUnplaced;
}

eccdb::DesignBlockTermDirection toIoDirection(IOPinDirection direction) noexcept
{
  switch (direction) {
    case IOPinDirection::kInput:
      return eccdb::DesignBlockTermDirection::kInput;
    case IOPinDirection::kOutput:
    case IOPinDirection::kOutputTriState:
      return eccdb::DesignBlockTermDirection::kOutput;
    case IOPinDirection::kInOut:
      return eccdb::DesignBlockTermDirection::kInOut;
    case IOPinDirection::kFeedThru:
      return eccdb::DesignBlockTermDirection::kFeedThru;
    default:
      return eccdb::DesignBlockTermDirection::kNone;
  }
}

std::optional<eccdb::TechRoutingLayerId> firstRoutingLayer(const eccdb::PhysicalDesignService& physical)
{
  std::optional<eccdb::TechRoutingLayerId> first;
  physical.forEachRoutingLayer([&](auto id, auto, auto, const auto&, const auto&) {
    if (!first) first = id;
  });
  return first;
}

std::optional<eccdb::TechRoutingLayerId> macroTopRoutingLayer(const eccdb::PhysicalDesignService& physical,
                                                               eccdb::DesignInstanceId instance)
{
  std::optional<eccdb::TechRoutingLayerId> top;
  const auto consider_rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
    const auto routing = eccdb::TechRoutingLayerId{rectangle.layer.entity()};
    const auto candidate_position = physical.layerPosition(rectangle.layer).value_or(0u);
    const auto top_position = top ? physical.layerPosition(eccdb::TechLayerId{top->entity()}).value_or(0u) : 0u;
    if (!top || candidate_position > top_position) {
      top = routing;
    }
  };
  const auto consider_via = [&](const eccdb::PhysicalViaPlacement& placement) {
    const auto visitor = eccdb_detail::routingRectangles(physical, consider_rectangle);
    if (placement.tech_via) {
      physical.forEachTechViaGeometry(placement.tech_via, placement.origin, placement.orientation, visitor);
    } else if (placement.design_via) {
      physical.forEachDesignViaGeometry(placement.design_via, placement.origin, placement.orientation, visitor);
    }
  };
  auto visitor = eccdb_detail::routingRectangles(physical, consider_rectangle);
  visitor.via = consider_via;
  for (const auto term : physical.instanceTerms(instance)) {
    const auto& instance_term = physical.instanceTerm(term);
    for (const auto pin : physical.masterPorts(instance_term.master_term)) {
      physical.forEachPlacedInstanceMasterPinGeometry(term, pin, visitor);
    }
  }
  physical.forEachPlacedMasterObstructionGeometry(instance, visitor);
  return top;
}

eccdb::DesignInstanceId requireInstance(const eccdb::PhysicalDesignService& physical, std::string_view name)
{
  const auto id = physical.design().netlistStorage().findInstance(name);
  if (!id) {
    throw std::invalid_argument("iFP native adapter cannot find instance: " + std::string{name});
  }
  return id;
}

bool isIoRingCell(std::string_view name) noexcept
{
  return name.starts_with("IO_FILL_") || name.starts_with("IO_CORNER_") || name.starts_with("IO_POWER_")
         || name.starts_with("IO_RING_") || name.starts_with("IO_BOND_");
}

bool isEndcapOrTap(std::string_view name) noexcept
{
  return name.starts_with("BNDRY_CAP_") || name.starts_with("WELLTAP_");
}

std::string allocateIpfRerunName(const eccdb::PhysicalDesignService& physical,
                                 std::unordered_set<std::string>& reserved,
                                 std::string_view base)
{
  for (uint64_t suffix = 1; suffix != 0; ++suffix) {
    auto candidate = std::string{base} + "__IFP_RERUN_" + std::to_string(suffix);
    if (reserved.contains(candidate) || physical.design().netlistStorage().findInstance(candidate)) {
      continue;
    }
    reserved.insert(candidate);
    return candidate;
  }
  throw std::overflow_error("iFP native output exhausted rerun instance names");
}

void writeIoPins(eccdb::DatabaseContext& context, Database& database)
{
  const eccdb::PhysicalDesignService physical{context};
  eccdb::FloorplanService floorplan{context};

  for (auto& pin : database.get_io_pin_list()) {
    if (!pin.is_updated()) {
      continue;
    }
    auto term = physical.design().netlistStorage().findBlockTerm(pin.get_name());
    if (!term) {
      // iFP updates existing terminals; IOPin does not carry the Net/USE/
      // direction metadata required to construct a new logical terminal.
      throw std::invalid_argument("iFP output references an unknown IO terminal: " + pin.get_name());
    }

    const auto status = placementStatus(pin);
    const auto origin = eccdb::Point{pin.get_x(), pin.get_y()};
    const auto orientation = toDesignOrientation(pin.get_orient());
    // iFP's port_exist tracks explicit DEF +PORT syntax, not whether any
    // physical geometry exists. Preserve it unless the tool updates it.
    const auto previous_ports = physical.blockPins(term);
    const bool previously_explicit = previous_ports.empty() ? pin.get_port_exist()
        : (physical.blockPin(previous_ports.front()).flags & eccdb::DesignBlockPinFlag::kExplicit) != 0u;
    const bool explicit_ports = pin.is_port_exist_updated() ? pin.get_port_exist() : previously_explicit;
    const auto build_new_ports = [&]() {
      std::vector<eccdb::DesignBlockPin> inputs;
      inputs.reserve(pin.get_new_port_list().size());
      for (const auto& port : pin.get_new_port_list()) {
        const auto layer = requireRoutingLayer(physical, port.get_layer_name());
        if (explicit_ports || inputs.empty()) {
          // Explicit PORTs may have independent anchors. Implicit geometry
          // shares the PIN anchor, including IOPlacer's direct-location form.
          const auto port_origin = explicit_ports && port.get_placed() ? eccdb::Point{port.get_x(), port.get_y()} : origin;
          inputs.push_back(eccdb::DesignBlockPin{
              .flags = eccdb::DesignBlockPinFlag::kHasPlacement | (explicit_ports ? eccdb::DesignBlockPinFlag::kExplicit : 0u),
              .placement_status = status,
              .origin = port_origin,
              .orientation = orientation});
        }
        // Upstream emits all implicit geometry under one PIN, rather than
        // treating each new rectangle as a separate explicit PORT group.
        inputs.back().rectangles.push_back(eccdb::DesignPinRectangle{.layer = eccdb::TechLayerId{layer.entity()},
                                                                      .rectangle = toRect(port)});
      }
      return inputs;
    };

    // Match iFP's upstream writer: updated carries the complete new PORT
    // list, including an empty list that clears the old physical geometry.
    // Keep the logical terminal and its connectivity while replacing ports.
    static_cast<void>(floorplan.replaceAllBlockPinPorts(term, build_new_ports()));
    pin.get_new_port_list().clear();
    pin.set_updated(false);
  }
}

void writeInstanceNameChanges(eccdb::DatabaseContext& context, Database& database)
{
  auto& renames = database.get_instance_rename_map();
  if (renames.empty()) {
    return;
  }

  // Validate the whole batch before moving any names. A destination may
  // already exist only if this batch also vacates it.
  const eccdb::PhysicalDesignService physical{context};
  const auto& netlist = physical.design().netlistStorage();
  std::unordered_set<std::string_view> targets;
  std::vector<std::pair<eccdb::DesignInstanceId, std::string>> pending;
  pending.reserve(renames.size());
  for (const auto& [source, target] : renames) {
    if (target.empty() || !targets.insert(target).second || (!renames.contains(target) && netlist.findInstance(target))) {
      throw std::invalid_argument("iFP native output invalid instance rename target: " + target);
    }
    pending.emplace_back(requireInstance(physical, source), target);
  }

  eccdb::InstanceService instances{context};
  for (std::size_t i = 0; i < pending.size(); ++i) {
    auto temporary = "__IFP_IO_POWER_RENAME_TMP_" + std::to_string(i);
    while (netlist.findInstance(temporary) || targets.contains(temporary)) {
      temporary += "_";
    }
    instances.rename(pending[i].first, std::move(temporary));
  }
  for (auto& [id, target] : pending) {
    instances.rename(id, std::move(target));
  }

  // PDNGenerator rebuilds bindings from the final instance names. Imported
  // bindings still use the original names, so apply the batch exactly once.
  for (auto& pg_net : database.get_pg_net_list()) {
    if (pg_net.get_generated()) {
      continue;
    }
    auto& pins = pg_net.get_instance_pins();
    for (auto& pin : pins) {
      if (const auto it = renames.find(pin.first); it != renames.end()) {
        pin.first = it->second;
      }
    }
    // Only destinations can acquire duplicates. Keep the first occurrence.
    std::set<std::pair<std::string, std::string>> seen;
    std::erase_if(pins, [&](const auto& pin) { return targets.contains(pin.first) && !seen.insert(pin).second; });
  }
  renames.clear();
}

void writeInstances(eccdb::DatabaseContext& context, Database& database)
{
  const eccdb::PhysicalDesignService physical{context};
  eccdb::InstanceService instances{context};
  eccdb::FloorplanService floorplan{context};
  auto& database_instances = database.get_instance_list();
  std::set<std::pair<std::string, std::string>> removed_pins;
  std::unordered_map<std::string, std::size_t> generated_indices;
  generated_indices.reserve(database_instances.size());
  std::unordered_set<std::string> reserved_names;
  reserved_names.reserve(database_instances.size());
  for (std::size_t index = 0; index < database_instances.size(); ++index) {
    const auto& instance = database_instances[index];
    if (instance.is_delete_instance()) {
      continue;
    }
    if (instance.get_name().empty()) {
      throw std::invalid_argument("iFP native output generated an instance with an empty name");
    }
    reserved_names.insert(instance.get_name());
    if (instance.is_new_instance()) {
      const auto [unused, inserted] = generated_indices.emplace(instance.get_name(), index);
      if (!inserted) {
        throw std::invalid_argument("iFP native output generated a duplicate instance name: " + instance.get_name());
      }
    }
  }

  for (auto& instance : database_instances) {
    const auto& name = instance.get_name();
    auto id = physical.design().netlistStorage().findInstance(name);
    if (instance.is_delete_instance()) {
      if (!instance.is_from_netlist() && id && physical.instance(id).source == eccdb::DesignInstanceSource::kDist) {
        static_cast<void>(instances.destroy(id));
      }
      continue;
    }
    const bool generated = instance.is_new_instance();
    // A generated replacement takes precedence over the original projection.
    if (!generated && generated_indices.contains(name)) {
      continue;
    }
    if (!generated && !id) {
      throw std::invalid_argument("iFP native adapter cannot find instance: " + name);
    }
    if (!generated && !instance.is_placement_updated()) {
      continue;
    }

    const bool io_ring = isIoRingCell(name);
    const auto master = (generated || io_ring) ? physical.library().cellMasterStorage().findCellMaster(instance.get_master_name())
                                               : physical.instance(id).master;
    if (!master) {
      throw std::invalid_argument("iFP native adapter cannot find master: " + instance.get_master_name());
    }
    if (id && (generated || physical.instance(id).master != master)) {
      const auto& stored = physical.instance(id);
      if (instance.is_from_netlist() || stored.source != eccdb::DesignInstanceSource::kDist || (!io_ring && !isEndcapOrTap(name))) {
        throw std::invalid_argument("iFP native output refuses to overwrite an existing non-distribution instance: " + name);
      }
      if (io_ring && stored.master != master) {
        // Resizing a gap can remove imported pins. An explicitly requested
        // IO power terminal must still be present on the replacement.
        for (const auto term : physical.instanceTerms(id)) {
          const auto& pin = physical.masterTerm(physical.instanceTerm(term).master_term).name;
          if (pin != instance.get_io_cell_pin_name() && !physical.library().masterTermStorage().findMasterTerm(master, pin)) {
            removed_pins.emplace(name, pin);
          }
        }
        instances.replaceMaster(id, master, /*preserve_pins=*/true);
      } else if (stored.master != master) {
        try {
          instances.swapMasterCompatible(id, master);
        } catch (const std::invalid_argument&) {
          // Retain an incompatible endcap or tap under its original name.
          instance.set_name(allocateIpfRerunName(physical, reserved_names, name));
          id = {};
        }
      }
    }

    const auto origin = eccdb::Point{instance.get_x(), instance.get_y()};
    const auto orientation = toDesignOrientation(instance.get_orient());
    const auto status = placementStatus(instance, isMacro(physical.master(master).type));
    if (id) {
      instances.place(id, origin, orientation, status);
    } else {
      static_cast<void>(instances.create({.name = instance.get_name(),
                                          .master = master,
                                          .origin = origin,
                                          .orientation = orientation,
                                          .placement_status = status,
                                          .source = eccdb::DesignInstanceSource::kDist}));
    }
    instance.set_new_instance(false);
    instance.set_placement_updated(false);
  }

  if (!removed_pins.empty()) {
    for (auto& pg_net : database.get_pg_net_list()) {
      if (!pg_net.get_generated()) {
        std::erase_if(pg_net.get_instance_pins(), [&](const auto& pin) { return removed_pins.contains(pin); });
      }
    }
  }

  for (const auto& instance : database.get_instance_list()) {
    if (instance.is_delete_instance() || !instance.get_macro() || !instance.get_placed()) {
      continue;
    }
    const auto id = requireInstance(physical, instance.get_name());
    const auto& macro = instance.get_bounding_rect();
    const auto& placement_halo = instance.get_placement_halo_rect();
    if (hasArea(macro) && hasArea(placement_halo) && placement_halo.get_ll_x() <= macro.get_ll_x()
        && placement_halo.get_ll_y() <= macro.get_ll_y() && placement_halo.get_ur_x() >= macro.get_ur_x()
        && placement_halo.get_ur_y() >= macro.get_ur_y()) {
      floorplan.setInstanceHalo(id,
                                {.left = macro.get_ll_x() - placement_halo.get_ll_x(),
                                 .bottom = macro.get_ll_y() - placement_halo.get_ll_y(),
                                 .right = placement_halo.get_ur_x() - macro.get_ur_x(),
                                 .top = placement_halo.get_ur_y() - macro.get_ur_y()},
                                false);
    }
  }

  const auto bottom_layer = firstRoutingLayer(physical);
  if (!bottom_layer) {
    return;
  }
  for (const auto& instance : database.get_instance_list()) {
    if (instance.is_delete_instance() || !instance.get_macro() || !instance.get_placed()) {
      continue;
    }
    const auto id = requireInstance(physical, instance.get_name());
    const auto& macro = instance.get_bounding_rect();
    const auto& route_halo = instance.get_routing_halo_rect();
    if (!hasArea(macro) || !hasArea(route_halo) || route_halo.get_ll_x() > macro.get_ll_x()
        || route_halo.get_ll_y() > macro.get_ll_y() || route_halo.get_ur_x() < macro.get_ur_x()
        || route_halo.get_ur_y() < macro.get_ur_y()) {
      continue;
    }
    const int32_t left = macro.get_ll_x() - route_halo.get_ll_x();
    const int32_t bottom = macro.get_ll_y() - route_halo.get_ll_y();
    const int32_t right = route_halo.get_ur_x() - macro.get_ur_x();
    const int32_t top = route_halo.get_ur_y() - macro.get_ur_y();
    if (left < 0 || left != bottom || left != right || left != top) {
      continue;
    }
    const auto top_layer = macroTopRoutingLayer(physical, id);
    if (!top_layer) {
      continue;
    }
    floorplan.setInstanceRouteHalo(id, {.distance = left, .min_layer = *bottom_layer, .max_layer = *top_layer});
  }
}

void writeMacroBlockages(eccdb::DatabaseContext& context, const Database& database)
{
  if (database.get_macro_routing_blockage_list().empty()) return;
  const eccdb::PhysicalDesignService physical{context};
  eccdb::ConstraintService constraints{context};
  std::set<std::tuple<uint64_t, bool, int32_t, int32_t, int32_t, int32_t>> seen;
  physical.forEachRoutingBlockage([&](auto, const eccdb::DesignBlockage& blockage) {
    const bool except_pg = (blockage.flags & eccdb::DesignBlockageFlag::kExceptPgNet) != 0;
    for (const auto& rect : blockage.geometry.rects) {
      seen.emplace(blockage.layer.packed(), except_pg, rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y);
    }
  });
  for (const auto& [name, rect, except_pg] : database.get_macro_routing_blockage_list()) {
    const auto layer = requireRoutingLayer(physical, name);
    const eccdb::Rect box{rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()};
    if (!seen.emplace(layer.packed(), except_pg, box.ll_x, box.ll_y, box.ur_x, box.ur_y).second) continue;
    const auto flags = eccdb::DesignBlockageFlag::kHasLayer | (except_pg ? eccdb::DesignBlockageFlag::kExceptPgNet : 0u);
    static_cast<void>(constraints.createBlockage({.kind = eccdb::DesignBlockageKind::kRouting,
                                                  .flags = flags, .layer = eccdb::TechLayerId{layer.entity()},
                                                  .geometry = {.rects = {box}}}));
  }
}

using SupplyPorts = std::map<std::string, std::vector<eccdb::DesignBlockPin>>;

eccdb::DesignBlockPin supplyBlockPin(const eccdb::PhysicalDesignService& physical, const IOPort& port)
{
  const auto layer = requireRoutingLayer(physical, port.get_layer_name());
  const auto x = port.get_x();
  const auto y = port.get_y();
  const eccdb::Rect box{port.get_ll_x() - x, port.get_ll_y() - y, port.get_ur_x() - x, port.get_ur_y() - y};
  return {.flags = eccdb::DesignBlockPinFlag::kExplicit | eccdb::DesignBlockPinFlag::kHasPlacement,
          .placement_status = eccdb::DesignPlacementStatus::kFixed,
          .origin = {x, y},
          .orientation = eccdb::DesignOrientation::kN,
          .rectangles = {{.layer = eccdb::TechLayerId{layer.entity()}, .rectangle = box}}};
}

inline std::set<std::string> nonPowerPadMasters(const Config& config)
{
  std::set<std::string> excluded;
  if (!hasIOCellDefinition(config)) {
    return excluded;
  }
  const nlohmann::json definition = resolveIOCellDefinitionJson(config);
  for (const auto* key : {"ring_cells", "filler_masters"}) {
    for (const auto& member : definition.value(key, nlohmann::json::array())) {
      excluded.insert(member.at("master").get<std::string>());
    }
  }
  if (definition.contains("corner")) {
    excluded.insert(definition.at("corner").at("master").get<std::string>());
  }
  if (definition.contains("bond_pads") && definition["bond_pads"].is_object() && definition["bond_pads"].contains("masters")
      && definition["bond_pads"]["masters"].is_object()) {
    for (const auto& [master_name, _] : definition["bond_pads"]["masters"].items()) {
      excluded.insert(master_name);
    }
  }
  return excluded;
}

SupplyPorts planSupplyPorts(const eccdb::PhysicalDesignService& physical, const Database& database)
{
  if (FPDM.getConfig().io_placer_mode != IOPlacerMode::kIOCell || database.get_pg_net_list().empty()) {
    return {};
  }
  const auto excluded = nonPowerPadMasters(FPDM.getConfig());
  // Only power pads bound by IOCellPlacer provide external access. Matching a
  // wildcard supply on a signal pad or a ring filler is insufficient.
  std::map<std::string, std::map<std::string, const Instance*>> pads;
  for (const auto& pad : database.get_instance_list()) {
    if (!pad.get_io_cell_net_name().empty() && !pad.get_io_cell_pin_name().empty() && pad.get_placed()
        && !pad.is_delete_instance() && !pad.get_macro() && !excluded.contains(pad.get_master_name())
        && !pad.get_name().starts_with("IO_BOND_") && !pad.get_name().starts_with("IO_FILL_") && !pad.get_name().starts_with("IO_RING_")) {
      pads[pad.get_io_cell_net_name()].emplace(pad.get_name(), &pad);
    }
  }
  SupplyPorts result;
  const auto& netlist = physical.design().netlistStorage();
  for (const auto& net : database.get_pg_net_list()) {
    const auto& name = net.get_name();
    const auto group = pads.find(name);
    if (group == pads.end()) {
      continue;
    }
    std::vector<eccdb::DesignBlockPin> ports;
    for (const auto& [instance, pad] : group->second) {
      const auto& master = database.get_cell_master_map().at(pad->get_master_name());
      if (!master.get_pad() || master.get_pad_filler() || master.get_corner() || master.get_spacer()) {
        continue;
      }
      const auto& pin = pad->get_io_cell_pin_name();
      const auto type = master.get_pg_pin_types().find(pin);
      if (type != master.get_pg_pin_types().end() && type->second != net.get_type()) {
        throw std::invalid_argument("iFP supply type disagrees with pad terminal: " + instance + "/" + pin);
      }
      if (const auto port = IOCellPlacer::buildEmbeddedPadPort(*pad, master.get_pg_pin_shapes(), pin, true)) {
        ports.push_back(supplyBlockPin(physical, *port));
      } else {
        FPLOG.warn(Loc::current(), "No routing access rectangle for PG pin '", name, "' on PAD '", instance, "/", pin, "'.");
      }
    }
    if (ports.empty()) {
      continue;
    }
    const auto use = toSignalUse(net.get_type());
    const auto special = netlist.findSpecialNet(name);
    if (use == eccdb::DesignSignalUse::kNone || (special && netlist.net(special).use != use)) {
      throw std::invalid_argument("iFP supply net type mismatch: " + name);
    }
    if (const auto id = netlist.findBlockTerm(name)) {
      const auto& term = netlist.blockTerm(id);
      if (term.use != use || (term.special_net && term.special_net != special)
          || (term.net && (netlist.net(term.net).name != name || netlist.net(term.net).use != use))) {
        throw std::invalid_argument("iFP supply port conflicts with an existing terminal: " + name);
      }
    }
    if (!result.emplace(name, std::move(ports)).second) {
      throw std::invalid_argument("Duplicate iFP supply port: " + name);
    }
  }
  for (const auto& net : database.get_pg_net_list()) {
    for (const auto& [pin, direction] : net.get_io_pin_name_to_direction_map()) {
      if (pin != net.get_name() && result.contains(pin)) {
        throw std::invalid_argument("iFP supply port belongs to another PG net: " + pin);
      }
    }
  }
  return result;
}

void writePgNets(eccdb::DatabaseContext& context, Database& database, const SupplyPorts& supply_ports)
{
  const eccdb::PhysicalDesignService physical{context};
  eccdb::ConnectivityService connectivity{context};
  auto& netlist = context.design().netlistStorage();
  struct PgBinding
  {
    eccdb::DesignNetId net;
    std::unordered_set<std::string_view> wildcard_names;
  };
  std::vector<PgBinding> bindings;
  bindings.reserve(database.get_pg_net_list().size());

  // Register all wildcards before resolving any scoped connections.
  for (const auto& pg_net : database.get_pg_net_list()) {
    auto id = physical.design().netlistStorage().findSpecialNet(pg_net.get_name());
    if (!id) {
      id = connectivity.createNet(eccdb::DesignNet{.name = pg_net.get_name(), .use = toSignalUse(pg_net.get_type()),
                                                    .source = eccdb::DesignNetSource::kDist},
                                  true);
    }
    PgBinding binding{.net = id, .wildcard_names = {}};
    std::vector<std::string_view> wildcards;
    for (const auto& name : pg_net.get_instance_pin_name_list()) {
      if (!name.empty() && binding.wildcard_names.insert(name).second) {
        wildcards.push_back(name);
      }
    }
    connectivity.setSpecialNetWildcards(id, wildcards);
    bindings.push_back(std::move(binding));
  }

  std::size_t index = 0;
  for (const auto& pg_net : database.get_pg_net_list()) {
    const auto& [id, wildcard_names] = bindings[index++];
    const auto& name = pg_net.get_name();
    const auto plan = supply_ports.find(name);
    if (plan != supply_ports.end()) {
      auto term = netlist.findBlockTerm(name);
      if (!term) {
        term = connectivity.createBlockTerm({.name = name,
                                             .direction = eccdb::DesignBlockTermDirection::kInOut,
                                             .use = toSignalUse(pg_net.get_type()),
                                             .flags = eccdb::DesignBlockTermFlag::kSpecial});
      } else if (!(netlist.blockTerm(term).flags & eccdb::DesignBlockTermFlag::kSpecial)) {
        // DEF needs + SPECIAL to resolve a same-name regular and special pair on import.
        auto supply = netlist.blockTerm(term);
        supply.flags |= eccdb::DesignBlockTermFlag::kSpecial;
        netlist.updateBlockTerm(term, std::move(supply));
      }
      connectivity.connect(term, id);
      static_cast<void>(eccdb::FloorplanService{context}.replaceAllBlockPinPorts(term, plan->second));
    }
    for (const auto& [pin_name, direction] : pg_net.get_io_pin_name_to_direction_map()) {
      if (plan != supply_ports.end() && pin_name == name) {
        continue;
      }
      auto term = netlist.findBlockTerm(pin_name);
      if (!term) {
        term = connectivity.createBlockTerm(eccdb::DesignBlockTerm{.name = pin_name, .direction = toIoDirection(direction),
                                                                      .use = toSignalUse(pg_net.get_type())});
      }
      connectivity.connect(term, id);
    }

    if (!wildcard_names.empty()) {
      const auto terms = netlist.instanceTerms(id);
      const std::vector<eccdb::DesignInstanceTermId> snapshot(terms.begin(), terms.end());
      for (const auto term : snapshot) {
        const auto& name = physical.masterTerm(netlist.instanceTerm(term).master_term).name;
        if (wildcard_names.contains(name)) {
          connectivity.disconnect(term, id);
          if (netlist.specialNetForInstanceTerm(term) != id) {
            connectivity.connect(term, id);
          }
        }
      }
    }

    for (const auto& [instance_name, pin_name] : pg_net.get_instance_pins()) {
      const auto instance = netlist.findInstance(instance_name);
      if (!instance) {
        // Imported PG lists can still reference a surplus cell removed by writeInstances.
        const auto& indices = database.get_instance_name_to_idx_map();
        const auto it = indices.find(instance_name);
        if (it != indices.end() && database.get_instance_list().at(it->second).is_delete_instance()) {
          continue;
        }
        throw std::invalid_argument("iFP native adapter cannot find instance: " + instance_name);
      }
      const auto term = netlist.findInstanceTerm(instance, pin_name);
      if (!term) {
        throw std::invalid_argument("iFP native adapter cannot find PG terminal: " + instance_name + "/" + pin_name);
      }
      if (const auto explicit_net = netlist.instanceTerm(term).special_net) {
        if (explicit_net == id && !wildcard_names.contains(pin_name)) {
          continue;
        }
        connectivity.disconnect(term, explicit_net);
      }
      if (netlist.specialNetForInstanceTerm(term) != id) {
        connectivity.connect(term, id);
      }
    }
  }
}

void bindIoPowerTerminals(eccdb::DatabaseContext& context, const Database& database)
{
  const auto& netlist = context.design().netlistStorage();
  eccdb::ConnectivityService connectivity{context};
  for (const auto& instance : database.get_instance_list()) {
    const auto& name = instance.get_io_cell_net_name();
    const auto& pin = instance.get_io_cell_pin_name();
    if (instance.is_from_netlist() || instance.is_delete_instance() || name.empty() || pin.empty()) {
      continue;
    }
    const auto special = netlist.findSpecialNet(name);
    const auto net = special ? special : netlist.findRegularNet(name);
    if (!net) {
      continue;
    }
    const auto id = netlist.findInstance(instance.get_name());
    const auto term = id ? netlist.findInstanceTerm(id, pin) : eccdb::DesignInstanceTermId{};
    const auto regular = term ? netlist.instanceTerm(term).net : eccdb::DesignNetId{};
    const auto explicit_special = term ? netlist.instanceTerm(term).special_net : eccdb::DesignNetId{};
    const auto effective_special = term ? netlist.specialNetForInstanceTerm(term) : eccdb::DesignNetId{};
    if (!term || (regular && netlist.net(regular).name != name) || (explicit_special && netlist.net(explicit_special).name != name)
        || (!special && effective_special && netlist.net(effective_special).name != name)) {
      throw std::invalid_argument("iFP native adapter cannot bind IO power terminal " + instance.get_name() + "/" + pin + " to " + name);
    }
    if (special ? effective_special != special : regular != net) {
      connectivity.connect(term, net);
    }
  }
}

}  // namespace

void EccdbFpSource::output(Database& database)
{
  if (_database_context == nullptr || _database_context->technology() == nullptr || _database_context->library() == nullptr) {
    throw std::logic_error("iFP native adapter requires a complete DatabaseContext");
  }
  auto& context = *_database_context;
  const eccdb::PhysicalDesignService physical{context};
  eccdb::FloorplanService floorplan{context};

  const auto supply_ports = _macro_only ? SupplyPorts{} : planSupplyPorts(physical, database);
  writeInstanceNameChanges(context, database);
  if (_macro_only) {
    writeInstances(context, database);
    return;
  }
  if (database.is_die_updated()) {
    floorplan.setDieArea({.boundary = rectangleBoundary(database.get_die())});
    database.set_die_updated(false);
  }
  if (database.is_core_updated()) {
    floorplan.setCoreArea({.boundary = rectangleBoundary(database.get_core())});
    std::vector<eccdb::DesignRow> rows;
    rows.reserve(database.get_new_row_list().size());
    for (const auto& row : database.get_new_row_list()) {
      const auto site = physical.library().siteStorage().findSite(row.get_site_name());
      if (!site) {
        throw std::invalid_argument("iFP native adapter cannot find row site: " + row.get_site_name());
      }
      const auto& site_value = physical.site(site);
      const auto width = row.get_width();
      if (width <= 0 || site_value.width <= 0 || width % site_value.width != 0) {
        throw std::invalid_argument("iFP native adapter row width is not site-aligned");
      }
      rows.push_back(eccdb::DesignRow{.name = row.get_name(),
                                      .site = site,
                                      .origin = {row.get_ll_x(), row.get_ll_y()},
                                      .orientation = toDesignOrientation(row.get_orient()),
                                      .repeat_count_x = static_cast<uint32_t>(width / site_value.width),
                                      .repeat_count_y = 1u,
                                      .step_x = site_value.width,
                                      .step_y = 0,
                                      .flags = eccdb::DesignRowFlag::kHasDo | eccdb::DesignRowFlag::kHasStep});
    }
    static_cast<void>(floorplan.replaceRows(std::move(rows)));
    database.set_core_updated(false);
  }
  if (database.is_track_updated()) {
    if (!physical.hasDieArea()) {
      throw std::invalid_argument("iFP native adapter cannot output tracks without a die area");
    }
    const auto die = physical.dieBounds();
    std::vector<eccdb::DesignTrackGrid> grids;
    grids.reserve(database.get_new_track_list().size() * 2u);
    for (const auto& track : database.get_new_track_list()) {
      const auto layer = requireRoutingLayer(physical, track.get_layer_name());
      if (track.get_x_pitch() > 0) {
        const auto grid = boundedTrackGrid(die.ll_x, die.ur_x, track.get_x_offset(), track.get_x_pitch());
        if (grid.count > 0) {
          grids.push_back(eccdb::DesignTrackGrid{.axis = eccdb::DesignAxis::kX,
                                               .start = grid.start,
                                               .track_count = static_cast<uint32_t>(grid.count),
                                               .step = track.get_x_pitch(),
                                               .layers = {layer}});
        }
      }
      if (track.get_y_pitch() > 0) {
        const auto grid = boundedTrackGrid(die.ll_y, die.ur_y, track.get_y_offset(), track.get_y_pitch());
        if (grid.count > 0) {
          grids.push_back(eccdb::DesignTrackGrid{.axis = eccdb::DesignAxis::kY,
                                               .start = grid.start,
                                               .track_count = static_cast<uint32_t>(grid.count),
                                               .step = track.get_y_pitch(),
                                               .layers = {layer}});
        }
      }
    }
    static_cast<void>(floorplan.replaceTrackGrids(std::move(grids)));
    database.set_track_updated(false);
  }

  writeInstances(context, database);
  writeMacroBlockages(context, database);
  writeIoPins(context, database);
  writePgNets(context, database, supply_ports);
  bindIoPowerTerminals(context, database);
  eccdb_detail::writePgSegments(context, database, *_interface);
}

}  // namespace ifp

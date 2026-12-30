// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <limits>
#include <ranges>
#include <stdexcept>

#include "CtsEccdbAdapter.hh"
#include "adapters/common/TimingPinLocation.h"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/routing/RouteViaArray.h"
#include "design/routing/storage/DesignRoutingStorage.h"
#include "geometry/PhysicalDesignService.h"
#include "library/LibraryStore.h"

namespace eccdb::adapter::icts {
namespace {

using Metal = ::icts::ClockWirePinMetal;
using Physical = PhysicalDesignService;

auto isBlock(LibraryCellMasterType type) -> bool
{
  return type == LibraryCellMasterType::kBlock || type == LibraryCellMasterType::kBlockBlackbox
         || type == LibraryCellMasterType::kBlockSoft;
}

auto isCore(LibraryCellMasterType type) -> bool
{
  return type >= LibraryCellMasterType::kCore && type <= LibraryCellMasterType::kEndcapBottomRight;
}

auto cell(const Physical& physical, LibraryCellMasterId id) -> std::optional<::icts::ClockCellGeometry>
{
  if (!id)
    return std::nullopt;
  const auto& master = physical.master(id);
  if (master.width == 0 || master.height == 0 || !std::in_range<int32_t>(master.width) || !std::in_range<int32_t>(master.height))
    return std::nullopt;
  return ::icts::ClockCellGeometry{.width_dbu = static_cast<int32_t>(master.width),
                                   .height_dbu = static_cast<int32_t>(master.height),
                                   .input_offset_dbu = {0, 0},
                                   .output_offset_dbu = {0, 0},
                                   .site_name = master.site ? physical.site(*master.site).name : std::string{},
                                   .symmetry_x = master.symmetry_x,
                                   .symmetry_y = master.symmetry_y,
                                   .symmetry_r90 = master.symmetry_r90};
}

auto layerOrder(const Physical& physical, TechLayerId layer) -> int32_t
{
  const auto position = physical.layerPosition(layer);
  if (!position || !std::in_range<int32_t>(*position))
    throw std::invalid_argument("CTS metal has no technology stack index");
  return static_cast<int32_t>(*position);
}

auto metalRect(const Physical& physical, TechLayerId layer, Rect rect) -> std::optional<Metal>
{
  if (physical.layerKind(layer) != GeometryLayerKind::kRouting || rect.ll_x >= rect.ur_x || rect.ll_y >= rect.ur_y)
    return std::nullopt;
  const auto level = physical.routingLevel(TechRoutingLayerId{layer.entity()});
  if (!level || *level == 0 || !std::in_range<int32_t>(*level - 1U))
    throw std::invalid_argument("CTS metal has no routing level");
  return Metal{static_cast<int32_t>(*level - 1U), {rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y}};
}

// Execute the entire visit here: geometry and callbacks belong to this stack frame.
template <class Visit, class Append>
void visitMetal(const Physical& physical, Visit visit, Append append)
{
  const auto add = [&](TechLayerId layer, Rect bounds) {
    if (const auto metal = metalRect(physical, layer, bounds))
      append(*metal);
  };
  const PhysicalGeometryVisitor visitor{.rectangle = [&](const PhysicalLayerRect& shape) { add(shape.layer, shape.rectangle); },
                                        .polygon =
                                            [&](const PhysicalLayerPolygon& shape) {
                                              for (const auto rect : decomposePolygonToRectangles(shape.points))
                                                add(shape.layer, rect);
                                            },
                                        .via =
                                            [&](const PhysicalViaPlacement& via) {
                                              if (via.tech_via)
                                                physical.forEachTechViaGeometry(via.tech_via, via.origin, via.orientation, visitor);
                                              else
                                                physical.forEachDesignViaGeometry(via.design_via, via.origin, via.orientation, visitor);
                                            }};
  visit(visitor);
}

// Match the same entity order as DEF export and the placement environment.
template <class Visit>
void visitInstances(const Physical& physical, Visit visit)
{
  const auto ids = physical.design().netlistStorage().instances();
  for (const auto id : std::views::reverse(ids))
    visit(id, physical.instance(id), physical.instanceTerms(id));
}

// Keep a VIA's two landings in one connected group. Separate placements in
// a SPECIALNETS VIA statement are independent, even when their master is shared.
template <class Append>
void visitTrunks(const Physical& physical, DesignNetId net, Append append)
{
  if (!net)
    return;
  const auto& routing = physical.design().routingStorage();
  const auto rectangle = [&](TechLayerId layer, Rect rect) {
    if (const auto piece = metalRect(physical, layer, rect))
      append(std::vector<Metal>{*piece});
  };
  const auto append_via = [&](const auto& via, Point origin) {
    std::vector<Metal> group;
    visitMetal(
        physical,
        [&](const PhysicalGeometryVisitor& visitor) {
          visitor.via({via.tech_via, via.design_via, origin, via.orientation});
        },
        [&](Metal piece) { group.push_back(piece); });
    if (group.empty())
      throw std::invalid_argument("CTS routed via has no routing metal");
    append(std::move(group));
  };
  routing.forEachNetWireShape(net, [&](DesignWireId, const DesignWire&, DesignRouteShapeId id, const DesignRouteShape& shape, const auto*) {
    if (const auto* route = std::get_if<DesignRouteVia>(&shape.geometry)) {
      forEachRouteViaOrigin(*route, [&](Point origin) { append_via(route->via, origin); });
    } else if (!std::holds_alternative<DesignRoutePoint>(shape.geometry)) {
      rectangle(TechLayerId{shape.layer.entity()}, routing.shapeBoundingBox(id));
    }
  });
  routing.forEachNetGeometry(
      net, {.rectangle = [&](const DesignNetRectangle& shape) { rectangle(TechLayerId{shape.layer.entity()}, shape.rectangle); },
            .polygon =
                [&](const DesignNetPolygon& shape) {
                  for (const auto rect : decomposePolygonToRectangles(shape.points))
                    rectangle(TechLayerId{shape.layer.entity()}, rect);
                },
            .via =
                [&](const DesignNetVia& via) {
                  for (const auto origin : via.origins)
                    append_via(via, origin);
                }});
}

auto offset(const Physical& physical, LibraryMasterTermId id) -> std::optional<::icts::Point<int>>
{
  if (!id)
    return std::nullopt;
  std::optional<Rect> bounds;
  adapters::detail::TimingPinAverage average;
  adapters::forEachMasterPinRectangle(physical, id, [&](Rect r) {
    average.add(r);
    if (r.ll_x >= r.ur_x || r.ll_y >= r.ur_y)
      return;
    if (!bounds) {
      bounds = r;
      return;
    }
    bounds->ll_x = std::min(bounds->ll_x, r.ll_x);
    bounds->ll_y = std::min(bounds->ll_y, r.ll_y);
    bounds->ur_x = std::max(bounds->ur_x, r.ur_x);
    bounds->ur_y = std::max(bounds->ur_y, r.ur_y);
  });
  const auto anchor = average.location();
  if (!anchor || !bounds)
    return std::nullopt;
  return ::icts::CheckedClockPinOffset({anchor->x, anchor->y}, {bounds->ll_x, bounds->ll_y, bounds->ur_x, bounds->ur_y});
}

}  // namespace

auto CtsEccdbAdapter::queryCellMasterGeometry(const std::string& name) const -> std::optional<::icts::WrapperCellMasterGeometry>
{
  if (!isLayoutReady())
    return std::nullopt;
  const Physical physical{*_context};
  const auto master = physical.library().cellMasterStorage().findCellMaster(name);
  const auto footprint = cell(physical, master);
  if (!footprint || footprint->site_name.empty())
    return std::nullopt;
  ::icts::WrapperCellMasterGeometry result{.footprint = *footprint, .signal_pin_offsets = {}};
  for (const auto id : physical.master(master).terms) {
    const auto& pin = physical.masterTerm(id);
    if (pin.use == LibraryMasterTermUse::kPower || pin.use == LibraryMasterTermUse::kGround)
      continue;
    const auto point = offset(physical, id);
    if (!point || point->get_x() < 0 || point->get_x() > footprint->width_dbu || point->get_y() < 0
        || point->get_y() > footprint->height_dbu || !result.signal_pin_offsets.emplace(pin.name, *point).second)
      return std::nullopt;
  }
  return result;
}

auto CtsEccdbAdapter::queryClockBufferGeometry(const std::string& name, const std::string& input, const std::string& output) const
    -> std::optional<::icts::WrapperClockBufferGeometry>
{
  if (!isLayoutReady() || input.empty() || output.empty() || input == output)
    return std::nullopt;
  const Physical physical{*_context};
  const auto master = physical.library().cellMasterStorage().findCellMaster(name);
  auto result = cell(physical, master);
  if (!result)
    return std::nullopt;
  const auto& terms = physical.library().masterTermStorage();
  const auto in = terms.findMasterTerm(master, input);
  const auto out = terms.findMasterTerm(master, output);
  if (!in || !out || physical.masterTerm(in).direction != LibraryMasterTermDirection::kInput
      || physical.masterTerm(out).direction != LibraryMasterTermDirection::kOutput)
    return std::nullopt;
  auto a = offset(physical, in);
  auto b = offset(physical, out);
  if (!a || !b)
    return std::nullopt;
  result->input_offset_dbu = *a;
  result->output_offset_dbu = *b;
  return result;
}

auto CtsEccdbAdapter::queryPinRoutingLayers(const std::string& master_name, const std::string& name) const -> std::vector<int32_t>
{
  std::vector<int32_t> result;
  if (!isDesignReady())
    return result;
  const Physical physical{*_context};
  visitMetal(
      physical,
      [&](const auto& visitor) {
        if (master_name.empty()) {
          if (const auto pin = physical.design().netlistStorage().findBlockTerm(name))
            physical.forEachIoPinGeometry(pin, visitor);
        } else if (const auto master = physical.library().cellMasterStorage().findCellMaster(master_name)) {
          if (const auto pin = physical.library().masterTermStorage().findMasterTerm(master, name))
            for (const auto port : physical.masterPorts(pin))
              physical.forEachMasterPinGeometry(port, visitor);
        }
      },
      [&](const Metal& piece) { result.push_back(piece.layer_id); });
  std::ranges::sort(result);
  result.erase(std::ranges::unique(result).begin(), result.end());
  return result;
}

auto CtsEccdbAdapter::queryPinShapes(const std::string& instance_name, const std::string& master_name, const std::string& name,
                                     bool local) const -> std::optional<::icts::CtsPinShapes>
{
  if (!isDesignReady())
    return std::nullopt;
  const Physical physical{*_context};
  const auto& nets = physical.design().netlistStorage();
  ::icts::CtsPinShapes result;
  const auto add = [&](const Metal& piece) { result.metal.push_back(piece); };
  DesignNetId regular;
  DesignNetId special;
  if (master_name.empty()) {
    const auto id = nets.findBlockTerm(name);
    if (!id || local)
      return std::nullopt;
    const auto anchor = adapters::timingBlockPinLocation(physical, id);
    if (!anchor)
      return std::nullopt;
    result.anchor = {anchor->x, anchor->y};
    visitMetal(
        physical, [&](const auto& visitor) { physical.forEachIoPinGeometry(id, visitor); }, add);
    regular = nets.blockTerm(id).net;
    special = nets.blockTerm(id).special_net;
  } else {
    const auto master = physical.library().cellMasterStorage().findCellMaster(master_name);
    if (!master)
      return std::nullopt;
    const auto term = physical.library().masterTermStorage().findMasterTerm(master, name);
    if (!term)
      return std::nullopt;
    const auto anchor = adapters::timingMasterPinLocation(physical, term);
    if (!anchor)
      return std::nullopt;
    if (local) {
      const auto footprint = cell(physical, master);
      if (!footprint)
        return std::nullopt;
      result.geometry = *footprint;
      result.geometry.input_offset_dbu = result.geometry.output_offset_dbu = {anchor->x, anchor->y};
      visitMetal(
          physical,
          [&](const auto& visitor) {
            for (const auto port : physical.masterPorts(term))
              physical.forEachMasterPinGeometry(port, visitor);
          },
          add);
    } else {
      const auto inst = nets.findInstance(instance_name);
      if (!inst || physical.instance(inst).master != master || !physical.isPlaced(inst))
        return std::nullopt;
      const auto pin = nets.findInstanceTerm(inst, term);
      if (!pin)
        return std::nullopt;
      const auto placed = physical.placeInstanceMasterPoint(inst, *anchor);
      result.anchor = {placed.x, placed.y};
      visitMetal(
          physical, [&](const auto& visitor) { physical.forEachPlacedInstancePinGeometry(pin, visitor); }, add);
      regular = physical.instanceTerm(pin).net;
      special = physical.instanceTerm(pin).special_net;
    }
  }
  if (result.metal.empty())
    return std::nullopt;
  if (!special && regular)
    special = nets.findSpecialNet(nets.net(regular).name);
  visitTrunks(physical, special, [&](std::vector<Metal> group) { result.trunk.push_back(std::move(group)); });
  return result;
}

auto CtsEccdbAdapter::queryMacroObstructions(bool fixed_only) const -> std::vector<Metal>
{
  std::vector<Metal> result;
  if (!isDesignReady())
    return result;
  const Physical physical{*_context};
  visitInstances(physical, [&](DesignInstanceId id, const DesignInstance& inst, auto) {
    if (!physical.isPlaced(id) || (fixed_only && inst.placement_status == DesignPlacementStatus::kPlaced)
        || !isBlock(physical.master(inst.master).type))
      return;
    visitMetal(
        physical, [&](const auto& visitor) { physical.forEachPlacedMasterObstructionGeometry(id, visitor); },
        [&](Metal m) { result.push_back(m); });
  });
  return result;
}

auto CtsEccdbAdapter::queryMacroShapes() const -> std::vector<::icts::CtsMacroShapes>
{
  std::vector<::icts::CtsMacroShapes> result;
  if (!isDesignReady())
    return result;
  const Physical physical{*_context};
  visitInstances(physical, [&](DesignInstanceId id, const DesignInstance& inst, auto terms) {
    if (!physical.isPlaced(id) || isCore(physical.master(inst.master).type))
      return;
    auto& entry = result.emplace_back();
    entry.name = inst.name;
    entry.instance = id.packed();
    entry.master = inst.master.packed();
    entry.orientation = static_cast<int>(inst.orientation);
    entry.origin = {inst.origin.x, inst.origin.y};
    if ((inst.flags & DesignInstanceFlag::kHasHalo) && !(inst.flags & DesignInstanceFlag::kHaloSoft)) {
      entry.left = inst.halo.left;
      entry.right = inst.halo.right;
      entry.bottom = inst.halo.bottom;
      entry.top = inst.halo.top;
    }
    if (inst.flags & DesignInstanceFlag::kHasRouteHalo) {
      entry.distance = inst.route_halo.distance;
      entry.low_order = layerOrder(physical, TechLayerId{inst.route_halo.min_layer.entity()});
      entry.high_order = layerOrder(physical, TechLayerId{inst.route_halo.max_layer.entity()});
    }
    visitMetal(
        physical,
        [&](const auto& visitor) {
          physical.forEachPlacedMasterObstructionGeometry(id, visitor);
          for (const auto pin : terms)
            physical.forEachPlacedInstancePinGeometry(pin, visitor);
        },
        [&](Metal m) { entry.metal[m.layer_id].push_back(m.rect); });
  });
  return result;
}

auto CtsEccdbAdapter::querySpecialNetMetal() const -> std::vector<Metal>
{
  std::vector<Metal> result;
  if (!isDesignReady())
    return result;
  const Physical physical{*_context};
  const auto special = physical.design().netlistStorage().specialNets();
  for (const auto id : std::views::reverse(special)) {
    visitTrunks(physical, id, [&](const auto& group) { result.insert(result.end(), group.begin(), group.end()); });
  }
  return result;
}

auto CtsEccdbAdapter::queryPlacedMetal(std::unordered_set<std::string>* movable, const std::unordered_set<std::string_view>* relevant) const
    -> std::optional<std::vector<::icts::ClockWireFixedMetal>>
{
  if (!isDesignReady())
    return std::nullopt;
  if (movable)
    movable->clear();
  const Physical physical{*_context};
  const auto& nets = physical.design().netlistStorage();
  const auto connectedName = [&](const auto& pin) {
    const auto id = pin.net ? pin.net : pin.special_net;
    return id ? nets.net(id).name : std::string{};
  };
  std::vector<::icts::ClockWireFixedMetal> result;
  visitInstances(physical, [&](DesignInstanceId id, const DesignInstance& inst, auto terms) {
    if (!physical.isPlaced(id))
      return;
    const auto type = physical.master(inst.master).type;
    const bool hard = inst.placement_status != DesignPlacementStatus::kPlaced || !isCore(type);
    if (!hard && movable && relevant && !relevant->contains(inst.name))
      return;
    for (const auto pin_id : terms) {
      const auto& pin = physical.instanceTerm(pin_id);
      bool present = false;
      visitMetal(
          physical, [&](const auto& visitor) { physical.forEachPlacedInstancePinGeometry(pin_id, visitor); },
          [&](Metal m) {
            present = true;
            if (hard || !movable)
              result.push_back({inst.name + '/' + physical.masterTerm(pin.master_term).name, connectedName(pin), m, inst.name, hard});
          });
      if (present && !hard && movable) {
        movable->insert(inst.name);
        return;
      }
    }
    if (isBlock(type))
      visitMetal(
          physical, [&](const auto& visitor) { physical.forEachPlacedMasterObstructionGeometry(id, visitor); },
          [&](Metal m) {
            result.push_back({{}, {}, m, inst.name, true});
          });
  });
  const auto pins = nets.blockTerms();
  for (const auto id : std::views::reverse(pins)) {
    const auto& pin = nets.blockTerm(id);
    visitMetal(
        physical, [&](const auto& visitor) { physical.forEachIoPinGeometry(id, visitor); },
        [&](Metal m) {
          result.push_back({pin.name, connectedName(pin), m, {}});
        });
  }
  const auto regular = nets.regularNets();
  for (const auto id : std::views::reverse(regular)) {
    const auto& net = nets.net(id);
    const auto append = [&](const auto& group) {
      for (const auto& piece : group)
        result.push_back({{}, net.name, piece, {}, true});
    };
    visitTrunks(physical, nets.findSpecialNet(net.name), append);
    visitTrunks(physical, id, append);
  }
  return result;
}

}  // namespace eccdb::adapter::icts

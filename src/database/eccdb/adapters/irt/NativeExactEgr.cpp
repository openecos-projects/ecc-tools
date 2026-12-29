// SPDX-License-Identifier: MulanPSL-2.0
#include "NativeExactEgr.h"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#include "EgrReadDetail.h"
#include "ExactEgr.hpp"
#include "service/context/DatabaseContext.h"

namespace eccdb::adapters {
namespace {

using irt::ExactEgrObstacleClass;

irt::ExactEgrBBox box(const Rect& r)
{
  return {r.ll_x, r.ll_y, r.ur_x, r.ur_y};
}

struct ExactReader
{
  const PhysicalDesignService& physical;
  const irt::ExactEgrConfig& config;
  irt::ExactEgrDesignSpec spec;
  std::unordered_map<uint64_t, int8_t> indices;
  std::unordered_set<uint64_t> active_nets;
  int32_t bottom = 0;
  int32_t top = 0;

  void readFloorplan()
  {
    if (!physical.hasDieArea())
      throw std::invalid_argument("ExactEgr requires a die area");
    spec.die = box(physical.dieBounds());
    spec.micron_dbu = physical.databaseUnitsPerMicron();
    spec.row_ll_x = spec.row_ll_y = INT32_MAX;
    physical.forEachRow([&](auto, const DesignRow& row) {
      spec.row_ll_x = std::min(spec.row_ll_x, row.origin.x);
      spec.row_ll_y = std::min(spec.row_ll_y, row.origin.y);
      if (!spec.row_height && row.site) {
        const auto& site = physical.site(row.site);
        spec.row_height = row.repeat_count_y == 1 ? site.height : site.width;
      }
    });
    if (spec.row_height <= 0)
      throw std::invalid_argument("ExactEgr requires standard-cell rows");

    physical.forEachRoutingLayer([&](auto id, auto, auto, const auto& info, const TechRoutingLayer& layer) {
      if (spec.layers.size() > INT8_MAX)
        throw std::overflow_error("ExactEgr routing layer index out of range");
      indices.emplace(TechLayerId{id.entity()}.packed(), static_cast<int8_t>(spec.layers.size()));
      const auto [horizontal, width, spacing, pitch] = egr_detail::layerGeometry(physical, id);
      auto& ls = spec.layers.emplace_back();
      ls.name = info.name;
      ls.horizontal = horizontal;
      ls.min_width = width;
      ls.spacing = spacing;
      ls.pitch = pitch;
      ls.track_offset = layer.offset_form == TechRoutingAxisValueForm::kNone ? pitch / 2 : (horizontal ? layer.offset_y : layer.offset_x);
      physical.design().floorplanStorage().forEachTrackGrid(id, [&](auto, const DesignTrackGrid& grid) {
        if (grid.track_count > INT32_MAX)
          throw std::overflow_error("ExactEgr track count out of range");
        ls.track_grids.push_back({grid.axis == DesignAxis::kY, grid.start, grid.step, static_cast<int32_t>(grid.track_count)});
      });
    });
    irt::resolveExactEgrLayerRange(spec.layers, config, bottom, top);
  }

  void obstacle(TechLayerId layer, Rect rect, ExactEgrObstacleClass cls)
  {
    const auto it = indices.find(layer.packed());
    if (it != indices.end() && it->second >= bottom && it->second <= top && rect.ll_x < rect.ur_x && rect.ll_y < rect.ur_y)
      spec.static_obstacles.push_back({it->second, rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y, cls});
  }

  void readPins(DesignNetId id, irt::ExactEgrNetSpec& net, bool keep_shapes)
  {
    int best_rank = 5;
    size_t driver = 0;
    const auto pin = [&](std::string name, bool macro, bool io, int rank, auto visit) {
      irt::ExactEgrPinSpec result;
      int32_t best = -1;
      Rect bounds;
      auto geometry = fixed_routing::geometryVisitor([&](TechLayerId layer, Rect rect) {
        const auto it = indices.find(layer.packed());
        if (it == indices.end())
          return;
        const auto index = it->second;
        if (keep_shapes)
          result.shapes.push_back({index, rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y});
        if (irt::isBetterPinRoutingLayer(index, best, bottom, top)) {
          best = index;
          bounds = rect;
        } else if (index == best) {
          bounds = bounds.united(rect);
        }
      });
      geometry.via = [&](const auto& via) { visitViaPlacement(physical, via, geometry); };
      visit(geometry);
      if (best < 0)
        return;
      result.name = std::move(name);
      result.is_macro_pin = macro;
      result.is_io_pin = io;
      result.physical_layer = static_cast<int8_t>(best);
      result.x_dbu = (int64_t(bounds.ll_x) + bounds.ur_x) / 2;
      result.y_dbu = (int64_t(bounds.ll_y) + bounds.ur_y) / 2;
      if (rank < best_rank) {
        best_rank = rank;
        driver = net.pins.size();
      }
      net.pins.push_back(std::move(result));
    };
    physical.forEachNetPin(
        id, {.instance_pin =
                 [&](auto term_id, const auto& term, const auto& instance, const auto& master_term) {
                   if (!physical.isPlaced(term.instance))
                     return;
                   const bool output = master_term.direction == LibraryMasterTermDirection::kOutput
                                       || master_term.direction == LibraryMasterTermDirection::kOutputTriState;
                   pin(instance.name + ":" + master_term.name, egr_detail::isBlock(physical.master(instance.master).type), false,
                       output ? 0 : 4, [&](const auto& visitor) { physical.forEachPlacedInstancePinGeometry(term_id, visitor); });
                 },
             .io_pin =
                 [&](auto port, const auto& term) {
                   const int rank = term.direction == DesignBlockTermDirection::kInput   ? 1
                                    : term.direction == DesignBlockTermDirection::kInOut ? 2
                                                                                         : 3;
                   pin(term.name, false, true, rank, [&](const auto& visitor) { physical.forEachIoPinGeometry(port, visitor); });
                 }});
    if (!net.pins.empty())
      net.pins[driver].is_driver = true;
  }

  void readMetal(DesignNetId id, ExactEgrObstacleClass cls, bool fixed_only, irt::ExactEgrNetSpec* partial = nullptr)
  {
    const auto metal = [&](TechLayerId layer, Rect rect) {
      obstacle(layer, rect, cls);
      if (partial && indices.contains(layer.packed()))
        partial->fixed_metal_rects.push_back({indices.at(layer.packed()), rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y});
    };
    const auto via = [&](const PhysicalViaPlacement& placement) {
      // One conductor connects both enclosure boxes of each individual via, including array elements.
      std::map<int8_t, Rect> boxes;
      visitViaPlacement(physical, placement, fixed_routing::geometryVisitor([&](TechLayerId layer, Rect rect) {
                          obstacle(layer, rect, cls);
                          if (partial && indices.contains(layer.packed())) {
                            auto [it, inserted] = boxes.emplace(indices.at(layer.packed()), rect);
                            if (!inserted) {
                              it->second = it->second.united(rect);
                              partial->has_approximate_fixed_geometry = true;
                            }
                          }
                        }));
      if (!partial)
        return;
      if (boxes.size() != 2) {
        partial->has_unsupported_fixed_geometry = true;
        return;
      }
      const auto& [low, low_rect] = *boxes.begin();
      const auto& [high, high_rect] = *boxes.rbegin();
      partial->fixed_vias.push_back({placement.origin.x, placement.origin.y, low, high, box(low_rect), box(high_rect), true});
    };
    egr_detail::visitNetGeometry(physical, id, metal, via);
    const auto& routing = physical.design().routingStorage();
    routing.forEachNetWireShape(id, [&](auto, const auto& wire, auto shape_id, const auto& shape, const auto*) {
      if (fixed_only && wire.status != DesignWireStatus::kFixed && wire.status != DesignWireStatus::kCover)
        return;
      const TechLayerId layer{shape.layer.entity()};
      if (const auto* transition = std::get_if<DesignRouteVia>(&shape.geometry)) {
        forEachRouteViaPlacement(*transition, via);
      } else if (const auto* patch = std::get_if<DesignRoutePatch>(&shape.geometry)) {
        metal(layer, patch->rectangle);
      } else if (const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry)) {
        if (partial && segment->begin.position.x != segment->end.position.x && segment->begin.position.y != segment->end.position.y)
          partial->has_unsupported_fixed_geometry = true;
        metal(layer, routing.shapeBoundingBox(shape_id));
      }
    });
  }

  void readNets()
  {
    physical.forEachSpecialNet([&](auto id, const auto&) { readMetal(id, ExactEgrObstacleClass::kPdn, false); });
    physical.forEachRegularNet([&](auto id, const DesignNet& source) {
      if (source.use == DesignSignalUse::kPower || source.use == DesignSignalUse::kGround) {
        readMetal(id, ExactEgrObstacleClass::kPdn, false);
        return;
      }
      const auto& nl = physical.design().netlistStorage();
      const auto terms = nl.instanceTerms(id);
      const bool direct
          = terms.size() == 1 && nl.blockTerms(id).size() == 1
            && egr_detail::isPad(physical.master(physical.instance(physical.instanceTerm(terms.front()).instance).master).type);
      const auto wires = fixed_routing::wireState(physical, id);
      const bool fixed = wires.fixed || !physical.design().routingStorage().netShapes(id).empty();
      const bool preserve = fixed_routing::preserve(physical, id, wires);
      auto& net = spec.nets.emplace_back();
      net.net_id = static_cast<int32_t>(spec.nets.size() - 1);
      net.name = source.name;
      net.is_clock = source.use == DesignSignalUse::kClock;
      net.is_fixed_routed = direct || preserve;
      net.is_complete_preroute = preserve && !net.is_clock && !direct && fixed_routing::fixedGeometryConnectsPins(physical, id);
      const bool partial = fixed && !net.is_clock && !net.is_fixed_routed;
      readPins(id, net, partial);
      const bool route = !net.is_fixed_routed && net.pins.size() >= 2 && (!net.is_clock || config.route_clock_nets);
      if (route)
        active_nets.insert(id.packed());
      const bool keep_routed = !route || config.respect_routed_wires;
      net.has_fixed_preroute = fixed || (wires.routed && keep_routed);
      if (net.has_fixed_preroute)
        readMetal(id, ExactEgrObstacleClass::kPreroute, !keep_routed, partial && route ? &net : nullptr);
    });
  }

  void readObstacles()
  {
    auto cls = ExactEgrObstacleClass::kBlockage;
    auto visitor = fixed_routing::geometryVisitor([&](TechLayerId layer, Rect rect) { obstacle(layer, rect, cls); });
    visitor.via = [&](const auto& via) { visitViaPlacement(physical, via, visitor); };
    physical.forEachInstance([&](auto id, const auto& inst, auto terms) {
      const auto type = physical.master(inst.master).type;
      const bool block = egr_detail::isBlock(type);
      const auto status = inst.placement_status;
      if (status != DesignPlacementStatus::kFixed && status != DesignPlacementStatus::kCover
          && !(status == DesignPlacementStatus::kPlaced && (block || egr_detail::isPad(type))))
        return;
      cls = block ? ExactEgrObstacleClass::kMacroObs : ExactEgrObstacleClass::kBlockage;
      physical.forEachPlacedMasterObstructionGeometry(id, visitor);
      for (auto term : terms)
        if (!active_nets.contains(physical.instanceTerm(term).net.packed()))
          physical.forEachPlacedInstancePinGeometry(term, visitor);
    });
    cls = ExactEgrObstacleClass::kBlockage;
    physical.forEachBlockTerm([&](auto id, const auto& port) {
      if (!active_nets.contains(port.net.packed()))
        physical.forEachIoPinGeometry(id, visitor);
    });
    physical.forEachRoutingBlockage([&](auto id, const auto&) { physical.forEachRoutingBlockageGeometry(id, visitor); });
  }
};

}  // namespace

irt::ExactEgrDesignSpec extractExactEgrSpec(DatabaseContext& context, const irt::ExactEgrConfig& config)
{
  const auto guard = context.freezeReads();
  const PhysicalDesignService physical(context);
  ExactReader reader{physical, config};
  reader.readFloorplan();
  reader.readNets();
  reader.readObstacles();
  return std::move(reader.spec);
}

}  // namespace eccdb::adapters

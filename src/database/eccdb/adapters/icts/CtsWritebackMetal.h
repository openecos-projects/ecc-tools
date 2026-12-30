// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <boost/geometry.hpp>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "adapters/common/PolygonRectDecomposer.h"
#include "service/geometry/RouteViaArray.h"
#include "storage/design/DesignStore.h"

namespace eccdb::adapter::icts::detail {

// Index only the trunks and proposed wire geometry. A conductor joins every
// enclosure of one via, but different members of a via array are independent.
class ClockMetal
{
  using XY = boost::geometry::model::point<int64_t, 2, boost::geometry::cs::cartesian>;
  using Box = boost::geometry::model::box<XY>;
  struct Owner
  {
    DesignNetId net;
    std::size_t component;
    bool proposed;
  };
  using Index = boost::geometry::index::rtree<std::pair<Box, Owner>, boost::geometry::index::quadratic<16>>;

 public:
  ClockMetal(const PhysicalDesignService& physical, std::string& failed) : _physical(physical), _failed(failed) {}
  void setSpacing(TechRoutingLayerId layer, int32_t gap)
  {
    _margin[TechLayerId{layer.entity()}.packed()] = std::max<int64_t>(0, static_cast<int64_t>(gap) - 1);
  }

  void stage(DesignNetId net, DesignNetId trunk, const std::vector<DesignRouteShape>& shapes)
  {
    _selected.emplace(net.packed(), net);
    _selected.emplace(trunk.packed(), net);
    wires(trunk, net);
    for (const auto& shape : shapes) {
      if (const auto* leg = std::get_if<DesignRouteSegment>(&shape.geometry)) {
        const auto a = leg->begin.position;
        const auto b = leg->end.position;
        const auto width = _physical.routingLayer(shape.layer).width;
        if (width <= 0)
          fail(net, "invalid_layered_clock_route");
        const int64_t low = width / 2, high = width - low;
        add(TechLayerId{shape.layer.entity()},
            Box{{std::min(a.x, b.x) - low, std::min(a.y, b.y) - low}, {std::max(a.x, b.x) + high, std::max(a.y, b.y) + high}},
            conductor(net, true));
      } else {
        via(std::get<DesignRouteVia>(shape.geometry), net, true);
      }
    }
  }

  void validate(std::span<const DesignInstanceId> retired)
  {
    const auto other = [&](DesignNetId id, const DesignNet&) {
      if (!_selected.contains(id.packed()))
        wires(id, {});
    };
    _physical.forEachRegularNet(other);
    _physical.forEachSpecialNet(other);
    // Retired cells are still available for rollback but absent in the
    // proposed layout. Do not count their obsolete pins or obstructions.
    std::unordered_set<uint64_t> removed;
    for (auto inst : retired)
      removed.insert(inst.packed());
    const auto obstacle = visitor({});
    _physical.forEachRoutingBlockage([&](auto id, const auto& blockage) {
      if (!blockage.component || !removed.contains(blockage.component.packed()))
        _physical.forEachRoutingBlockageGeometry(id, obstacle);
    });
    _physical.forEachInstance([&](auto inst, const auto&, auto terms) {
      if (removed.contains(inst.packed()))
        return;
      const bool placed = _physical.isPlaced(inst);
      if (placed)
        _physical.forEachPlacedMasterObstructionGeometry(inst, obstacle);
      for (auto pin : terms) {
        const auto& term = _physical.instanceTerm(pin);
        const auto net = term.net ? term.net : term.special_net;
        if (!placed) {
          if (_selected.contains(net.packed()))
            fail(_selected.at(net.packed()), "disconnected_layered_clock_route");
          continue;
        }
        pinGeometry(net, [&](const auto& emit) { _physical.forEachPlacedInstancePinGeometry(pin, emit); });
      }
    });
    _physical.forEachBlockTerm([&](DesignBlockTermId pin, const DesignBlockTerm& term) {
      pinGeometry(term.net ? term.net : term.special_net, [&](const auto& emit) {
        _physical.forEachBlockPin(pin, [&](auto id, const auto& port) {
          if ((port.flags & DesignBlockPinFlag::kHasPlacement) != 0 && port.placement_status != DesignPlacementStatus::kUnplaced)
            _physical.forEachBlockPinGeometry(id, emit);
        });
      });
    });
    const auto& fills = _physical.design().fillStorage();
    for (auto id : fills.fills()) {
      const auto& fill = fills.fill(id);
      for (auto r : fill.geometry.rects)
        obstacle.rectangle({.layer = fill.layer, .rectangle = r});
      for (const auto& p : fill.geometry.polygons)
        obstacle.polygon({.layer = fill.layer, .points = p.points});
      for (auto origin : fill.origins)
        obstacle.via({fill.tech_via, fill.design_via, origin});
    }
    for (const auto& [id, net] : _selected) {
      if (id != net.packed())
        continue;
      const auto& all = _conductors.at(id);
      if (all.empty() || std::ranges::any_of(all, [&](auto i) { return root(i) != root(all.front()); }))
        fail(net, "disconnected_layered_clock_route");
    }
  }

 private:
  [[noreturn]] void fail(DesignNetId net, const char* reason)
  {
    _failed = _physical.design().netlistStorage().net(net).name;
    throw std::invalid_argument(reason);
  }
  auto root(size_t i) -> size_t
  {
    while (_parent[i] != i) {
      _parent[i] = _parent[_parent[i]];
      i = _parent[i];
    }
    return i;
  }
  auto conductor(DesignNetId net, bool proposed = false) -> Owner
  {
    if (!net)
      return {};
    auto id = _parent.size();
    _parent.push_back(id);
    _conductors[net.packed()].push_back(id);
    return {net, id, proposed};
  }

  void add(TechLayerId layer, const Box& box, Owner owner, bool pin = false, int32_t spacing = 0)
  {
    namespace bg = boost::geometry;
    namespace bgi = boost::geometry::index;
    const auto key = layer.packed();
    if (!owner.net && !_index.contains(key))
      return;
    auto& index = _index[key];
    const auto kind = _physical.layerKind(layer);
    if (kind == GeometryLayerKind::kCut && !_margin.contains(key)) {
      int32_t cut_spacing = 0;
      _physical.forEachCutSpacingRule(TechCutLayerId{layer.entity()}, [&](auto, const auto& rule) {
        if (!rule.flags)
          cut_spacing = std::max(cut_spacing, rule.spacing);
      });
      _margin[key] = std::max<int64_t>(0, static_cast<int64_t>(cut_spacing) - 1);
    }
    const auto gap = std::max(_margin[key], static_cast<int64_t>(spacing) - 1);
    Box expanded{{bg::get<0, 0>(box) - gap, bg::get<0, 1>(box) - gap}, {bg::get<1, 0>(box) + gap, bg::get<1, 1>(box) + gap}};
    for (auto it = index.qbegin(bgi::intersects(expanded)); it != index.qend(); ++it) {
      if (it->second.net != owner.net || (kind == GeometryLayerKind::kCut && it->second.component != owner.component)) {
        // Existing metal anchors connectivity. Only a proposed shape can
        // introduce a spacing violation during this transaction.
        if (owner.proposed || it->second.proposed)
          fail(owner.proposed ? owner.net : it->second.net, "conflicting_layered_clock_route");
        continue;
      }
      // Via enclosures share one owner. CUT rectangles alone cannot connect
      // two distinct conductors.
      if (kind == GeometryLayerKind::kRouting && bg::intersects(it->first, box)) {
        // Match route_contacts::checkContact: an edge is a connection,
        // a point shared by two corners is not.
        const auto& other = it->first;
        if (std::max(bg::get<0, 0>(box), bg::get<0, 0>(other)) < std::min(bg::get<1, 0>(box), bg::get<1, 0>(other))
            || std::max(bg::get<0, 1>(box), bg::get<0, 1>(other)) < std::min(bg::get<1, 1>(box), bg::get<1, 1>(other)))
          _parent[root(owner.component)] = root(it->second.component);
      }
    }
    if (owner.net && !pin)
      index.insert({box, owner});
  }
  auto visitor(Owner owner, bool pin = false) -> PhysicalGeometryVisitor
  {
    const auto rect = [this, owner, pin](const auto& shape, Rect r) {
      add(shape.layer, Box{{r.ll_x, r.ll_y}, {r.ur_x, r.ur_y}}, owner, pin, shape.spacing);
    };
    return {.rectangle = [rect](const auto& s) { rect(s, s.rectangle); },
            .polygon =
                [rect](const auto& s) {
                  for (auto r : decomposePolygonToRectangles(s.points))
                    rect(s, r);
                },
            .via = [this, owner, pin](const auto& placement) { visitViaPlacement(_physical, placement, visitor(owner, pin)); }};
  }
  void pinGeometry(DesignNetId net, const auto& emit)
  {
    const auto found = _selected.find(net.packed());
    emit(visitor(found == _selected.end() ? Owner{} : conductor(found->second), true));
  }
  void via(const DesignRouteVia& v, DesignNetId net, bool proposed = false)
  {
    forEachRouteViaPlacement(v, [&](const auto& placement) { visitViaPlacement(_physical, placement, visitor(conductor(net, proposed))); });
  }
  void wires(DesignNetId id, DesignNetId owner)
  {
    const auto& routing = _physical.design().routingStorage();
    routing.forEachNetWireShape(id, [&](auto, const auto&, auto sid, const auto& shape, const auto*) {
      if (const auto* v = std::get_if<DesignRouteVia>(&shape.geometry))
        via(*v, owner);
      else if (!std::holds_alternative<DesignRoutePoint>(shape.geometry)) {
        const auto r = routing.shapeBoundingBox(sid);
        add(TechLayerId{shape.layer.entity()}, Box{{r.ll_x, r.ll_y}, {r.ur_x, r.ur_y}}, conductor(owner));
      }
    });
    routing.forEachNetGeometry(
        id,
        {.rectangle
         = [&](const auto& r) { visitor(conductor(owner)).rectangle({.layer = TechLayerId{r.layer.entity()}, .rectangle = r.rectangle}); },
         .polygon = [&](const auto& p) { visitor(conductor(owner)).polygon({.layer = TechLayerId{p.layer.entity()}, .points = p.points}); },
         .via =
             [&](const auto& v) {
               for (const auto origin : v.origins)
                 visitViaPlacement(_physical,
                                   {.tech_via = v.tech_via, .design_via = v.design_via, .origin = origin, .orientation = v.orientation},
                                   visitor(conductor(owner)));
             }});
  }

  const PhysicalDesignService& _physical;
  std::string& _failed;
  std::unordered_map<uint64_t, int64_t> _margin;
  std::unordered_map<uint64_t, Index> _index;
  std::unordered_map<uint64_t, DesignNetId> _selected;
  std::unordered_map<uint64_t, std::vector<size_t>> _conductors;
  std::vector<size_t> _parent;
};
}  // namespace eccdb::adapter::icts::detail

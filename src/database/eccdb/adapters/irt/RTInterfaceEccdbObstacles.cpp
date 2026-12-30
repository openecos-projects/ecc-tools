// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <iterator>
#include <variant>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "Obstacle.hpp"
#include "PlanarRect.hpp"
#include "RTInterface.hpp"
#include "RTInterfaceEccdb.h"
#include "RTInterfaceEccdbReadDetail.h"

namespace irt::eccdb_detail {

namespace {

// Move only electrically reachable metal into a pin's access shapes. The fixed
// index includes pin shapes, so other nets still see each rectangle exactly once.
void extendPinAccess(Net& net, std::vector<Obstacle>& metal, size_t first, const std::vector<std::pair<size_t, size_t>>& via_landings)
{
  using MetalIndex = bgi::rtree<std::pair<BGRectInt, size_t>, bgi::quadratic<16>>;
  std::map<int32_t, MetalIndex> layers;
  for (size_t i = first; i < metal.size(); ++i) {
    layers[metal[i].get_layer_idx()].insert({RTUTIL.convertToBGRectInt(metal[i].get_real_rect()), i});
  }
  std::unordered_map<size_t, std::pair<size_t, size_t>> vias;
  for (const auto& range : via_landings) {
    for (size_t i = range.first; i < range.second; ++i) {
      vias.emplace(i, range);
    }
  }
  std::vector<bool> reached(metal.size() - first);
  for (auto& pin : net.get_pin_list()) {
    auto& shapes = pin.get_routing_shape_list();
    const auto attach = [&](size_t index) {
      if (!reached[index - first]) {
        reached[index - first] = true;
        shapes.push_back(metal[index]);
      }
    };
    // Newly reached shapes can lead to another leg or a via, in either DEF order.
    for (size_t i = 0; i < shapes.size(); ++i) {
      const auto layer = layers.find(shapes[i].get_layer_idx());
      if (layer == layers.end()) {
        continue;
      }
      const auto box = RTUTIL.convertToBGRectInt(shapes[i].get_real_rect());
      for (auto it = layer->second.qbegin(bgi::intersects(box)); it != layer->second.qend(); ++it) {
        const auto index = it->second;
        if (reached[index - first]) {
          continue;
        }
        attach(index);
        if (auto via = vias.find(index); via != vias.end()) {
          for (size_t j = via->second.first; j < via->second.second; ++j) {
            attach(j);
          }
        }
      }
    }
  }
  size_t next = first;
  for (size_t i = first; i < metal.size(); ++i) {
    if (!reached[i - first]) {
      metal[next++] = metal[i];
    }
  }
  metal.resize(next);
}

struct ObstacleSink
{
  std::vector<Obstacle>& routing;
  std::vector<Obstacle>& cut;
  const EccdbLayerTable& layers;
  int32_t owner = -1;
};

Obstacle makeObstacle(int32_t ll_x, int32_t ll_y, int32_t ur_x, int32_t ur_y, int32_t layer_idx)
{
  Obstacle obstacle;
  obstacle.set_real_ll(ll_x, ll_y);
  obstacle.set_real_ur(ur_x, ur_y);
  obstacle.set_layer_idx(layer_idx);
  return obstacle;
}

void appendObstacle(ObstacleSink& sink, const EccdbLayerIndex& index, eccdb::Rect rect)
{
  if (index.wrap_idx < 0) {
    return;
  }
  std::vector<Obstacle>* target = nullptr;
  if (index.routing) {
    target = &sink.routing;
  } else if (index.cut) {
    target = &sink.cut;
  }
  if (target == nullptr) {
    return;
  }
  target->push_back(makeObstacle(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y, index.wrap_idx));
  target->back().set_net_idx(sink.owner);
}

void appendObstacle(ObstacleSink& sink, eccdb::TechLayerId layer, eccdb::Rect rect)
{
  const auto* index = sink.layers.find(layer);
  if (index != nullptr) {
    appendObstacle(sink, *index, rect);
  }
}

void appendObstacle(ObstacleSink& sink, const LayeredRect& shape)
{
  if (shape.index != nullptr) {
    appendObstacle(sink, *shape.index, shape.rect);
  } else {
    appendObstacle(sink, shape.layer, shape.rect);
  }
}

// iDB wrapObstacleList calls isSkipping(pin->get_net()), which is the regular
// net only. Special-net-only pins (VDD/VSS) have a null regular net and become
// obstacles. Do not fall back to special_net here.
eccdb::DesignNetId instancePinNet(const eccdb::DesignInstanceTerm& pin)
{
  return pin.net;
}

eccdb::DesignNetId ioPinNet(const eccdb::DesignBlockTerm& pin)
{
  return pin.net;
}

void resolveCachedLayers(ViaShapes& shapes, const EccdbLayerTable& layers)
{
  auto resolve = [&layers](LayeredRect& shape) { shape.index = layers.find(shape.layer); };
  for (auto& shape : shapes.routing) {
    resolve(shape);
  }
  for (auto& shape : shapes.cut) {
    resolve(shape);
  }
}

bool normalizeMasterObs(eccdb::LibraryCellMasterType type)
{
  using Type = eccdb::LibraryCellMasterType;
  return isBlockMaster(type) || isPadMaster(type) || type == Type::kRing || type == Type::kCover || type == Type::kCoverBump;
}

// Normalize once per oriented master. Keep the unmerged geometry for the
// one-available-layer tile pass and keep via landings and pin shapes separate.
void appendNormalizedRoutingObs(CachedMasterGeometry& geometry, const std::string& master_name)
{
  struct LayerObs
  {
    const LayeredRect* source = nullptr;
    std::vector<PlanarRect> rects;
  };
  std::map<int32_t, LayerObs> layers;
  for (const auto& shape : geometry.routing) {
    if (shape.index && shape.index->routing && shape.index->wrap_idx >= 0) {
      auto& layer = layers[shape.index->wrap_idx];
      layer.source = &shape;
      layer.rects.emplace_back(shape.rect.ll_x, shape.rect.ll_y, shape.rect.ur_x, shape.rect.ur_y);
    }
  }
  for (const auto& [id, layer] : layers) {
    bool fell_back = false;
    const auto normalized = RTUTIL.normalizeMacroRoutingObstacles(layer.rects, &fell_back);
    if (fell_back) {
      RTLOG.warn(Loc::current(), "Routing OBS component fallback for master ", master_name, " on layer ", id);
    }
    for (const auto& rect : normalized) {
      geometry.obstacle_routing.push_back({.layer = layer.source->layer,
                                           .rect = {rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()},
                                           .index = layer.source->index});
    }
  }
}

void appendMacroObs(Database& database, const eccdb::DesignInstance& instance, const eccdb::LibraryCellMaster& master,
                    const eccdb::LibraryMasterObs& obs, const EccdbLayerTable& layers)
{
  // The iRT wrapper looks up the first explicit SPACING for a layer, then
  // emits the original rectangles and bounding box of each matching clause.
  std::map<uint64_t, int32_t> spacing;
  for (const auto& clause : obs.layer_clauses) {
    if (clause.flags & eccdb::LibraryObsLayerFlag::kHasSpacing) {
      spacing.emplace(clause.layer.packed(), clause.spacing);
    }
  }
  MacroObs macro;
  for (const auto& clause : obs.layer_clauses) {
    const auto found = spacing.find(clause.layer.packed());
    const auto* index = layers.find(clause.layer);
    if (found == spacing.end() || found->second <= 0 || !index || index->wrap_idx < 0) {
      continue;
    }
    MacroObsLayer layer;
    layer.layer_idx = index->wrap_idx;
    layer.is_routing = index->routing;
    layer.min_spacing = found->second;
    eccdb::forEachGeometryRect(clause.geometry, [&](eccdb::Rect local) {
      const auto rect = placeMasterRect(local, instance.origin, instance.orientation, master.width, master.height);
      layer.obs_rect_list.emplace_back(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y);
    });
    if (!layer.obs_rect_list.empty()) {
      layer.bounding_box = RTUTIL.getBoundingBox(layer.obs_rect_list);
      macro.obs_layer_list.push_back(std::move(layer));
    }
  }
  if (!macro.obs_layer_list.empty()) {
    database.get_macro_obs_list().push_back(std::move(macro));
  }
}

void finalizeCachedObstacleGeometry(CachedMasterGeometry& geometry, const eccdb::LibraryCellMaster* obs_master = nullptr)
{
  const auto append_routing = [&geometry](const LayeredRect& shape) {
    if (shape.index != nullptr && shape.index->routing && shape.index->wrap_idx >= 0) {
      geometry.obstacle_routing.push_back(shape);
    }
  };
  const auto append_cut = [&geometry](const LayeredRect& shape) {
    if (shape.index != nullptr && shape.index->cut && shape.index->wrap_idx >= 0) {
      geometry.obstacle_cut.push_back(shape);
    }
  };

  geometry.obstacle_routing.reserve(geometry.routing.size() + geometry.vias.size() * 2u);
  geometry.obstacle_cut.reserve(geometry.cut.size());
  if (obs_master && normalizeMasterObs(obs_master->type)) {
    appendNormalizedRoutingObs(geometry, obs_master->name);
  } else {
    for (const auto& shape : geometry.routing) {
      append_routing(shape);
    }
  }
  for (const auto& shape : geometry.cut) {
    append_cut(shape);
  }

  std::vector<LayerBox> boxes;
  for (const auto& via : geometry.vias) {
    forEachViaRoutingBox(via, boxes, append_routing);
    for (const auto& shape : via.cut) {
      append_cut(shape);
    }
  }
}

class FixedObstacleSink
{
 public:
  FixedObstacleSink(std::span<Obstacle> routing, std::span<Obstacle> cut) : _routing(routing), _cut(cut) {}

  void append(const CachedMasterGeometry& geometry, eccdb::Point origin)
  {
    for (const auto& shape : geometry.obstacle_routing) {
      const auto rect = shape.rect.offset(origin.x, origin.y);
      _routing[_routing_index++] = makeObstacle(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y, shape.index->wrap_idx);
    }
    for (const auto& shape : geometry.obstacle_cut) {
      const auto rect = shape.rect.offset(origin.x, origin.y);
      _cut[_cut_index++] = makeObstacle(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y, shape.index->wrap_idx);
    }
  }

 private:
  std::span<Obstacle> _routing;
  std::span<Obstacle> _cut;
  size_t _routing_index = 0;
  size_t _cut_index = 0;
};

struct InstanceObstacleWork
{
  eccdb::LibraryCellMasterId master;
  eccdb::Point origin;
  eccdb::DesignOrientation orientation = eccdb::DesignOrientation::kN;
  std::span<const eccdb::DesignInstanceTermId> pins;
  size_t routing_offset = 0;
  size_t routing_count = 0;
  size_t cut_offset = 0;
  size_t cut_count = 0;
};

}  // namespace

void wrapNetsAndObstacles(Database& database, const Config& config, const eccdb::DesignStore& design, const eccdb::LibraryStore& library,
                           const eccdb::PhysicalDesignService& physical, const WrapperEntityTables& entities,
                           const EccdbLayerTable& layers, NetSkipCache& skip_cache)
{
  wrapNetsAndObstacles(database, config, design, library, physical, entities, layers, skip_cache, nullptr);
}

void wrapNetsAndObstacles(Database& database, const Config& config, const eccdb::DesignStore& design, const eccdb::LibraryStore& library,
                            const eccdb::PhysicalDesignService& physical, const WrapperEntityTables& entities,
                            const EccdbLayerTable& layers, NetSkipCache& skip_cache,
                            const std::unordered_set<std::string>* eco_dirty_nets)
{
  OrientedGeometryCache<CachedMasterGeometry> term_geometry_cache;
  auto& routing_layer_list = database.get_routing_layer_list();
  OrientedGeometryCache<CachedMasterGeometry> obs_geometry_cache;
  const auto build_obs_geometry = [&](eccdb::LibraryCellMasterId master_id, eccdb::DesignOrientation orientation) {
    CachedMasterGeometry geometry;
    const auto& master = entities.masters.get(master_id.entity());
    const auto width = master.width;
    const auto height = master.height;
    const auto* obs = entities.master_obs.tryGet(master_id.entity());
    if (obs != nullptr) {
      for (const auto& clause : obs->layer_clauses) {
        const auto* index = layers.find(clause.layer);
        if (index == nullptr) {
          continue;
        }
        eccdb::forEachGeometryRect(clause.geometry, [&](const eccdb::Rect& rect) {
          LayeredRect shape{.layer = clause.layer, .rect = placeMasterRect(rect, {}, orientation, width, height), .index = index};
          if (index->cut) {
            geometry.cut.push_back(shape);
          } else {
            geometry.routing.push_back(shape);
          }
        });
      }
      for (const auto& via : obs->vias) {
        const auto placed = placeMasterPoint(via.origin, {}, orientation, width, height);
        auto shapes = resolveViaShapes(physical, {.tech_via = via.via, .origin = placed, .orientation = orientation});
        resolveCachedLayers(shapes, layers);
        geometry.vias.push_back(std::move(shapes));
      }
    }
    finalizeCachedObstacleGeometry(geometry, &master);
    return geometry;
  };
  const auto build_term_geometry = [&](eccdb::LibraryMasterTermId term_id, eccdb::DesignOrientation orientation) {
    CachedMasterGeometry geometry;
    const auto& term = entities.master_terms.get(term_id.entity());
    const auto& master = entities.masters.get(term.master.entity());
    const auto width = master.width;
    const auto height = master.height;
    for (const auto port_id : term.ports) {
      const auto& port = entities.master_ports.get(port_id.entity());
      for (const auto& clause : port.layer_clauses) {
        const auto* index = layers.find(clause.layer);
        if (index == nullptr) {
          continue;
        }
        eccdb::forEachGeometryRect(clause.geometry, [&](const eccdb::Rect& rect) {
          LayeredRect shape{.layer = clause.layer, .rect = placeMasterRect(rect, {}, orientation, width, height), .index = index};
          if (index->cut) {
            geometry.cut.push_back(shape);
          } else {
            geometry.routing.push_back(shape);
          }
        });
      }
      for (const auto& via : port.vias) {
        const auto placed = placeMasterPoint(via.origin, {}, orientation, width, height);
        auto shapes = resolveViaShapes(physical, {.tech_via = via.via, .origin = placed, .orientation = orientation});
        resolveCachedLayers(shapes, layers);
        geometry.vias.push_back(std::move(shapes));
      }
    }
    finalizeCachedObstacleGeometry(geometry);
    return geometry;
  };

  {
    auto& routing_obstacle_list = database.get_routing_obstacle_list();
    auto& cut_obstacle_list = database.get_cut_obstacle_list();
    std::vector<int32_t> active_routing_layer_indices;
    if (!routing_layer_list.empty()) {
      int32_t bottom_layer_idx = 0;
      int32_t top_layer_idx = static_cast<int32_t>(routing_layer_list.size()) - 1;
      const std::string& bottom_layer_name = config.bottom_routing_layer;
      const std::string& top_layer_name = config.top_routing_layer;
      for (int32_t index = 0; index < static_cast<int32_t>(routing_layer_list.size()); ++index) {
        if (!bottom_layer_name.empty() && routing_layer_list[static_cast<size_t>(index)].get_layer_name() == bottom_layer_name) {
          bottom_layer_idx = index;
        }
        if (!top_layer_name.empty() && routing_layer_list[static_cast<size_t>(index)].get_layer_name() == top_layer_name) {
          top_layer_idx = index;
        }
      }
      for (int32_t index = bottom_layer_idx; index <= top_layer_idx; ++index) {
        active_routing_layer_indices.push_back(routing_layer_list[static_cast<size_t>(index)].get_layer_idx());
      }
    }
    std::vector<InstanceObstacleWork> instance_work;
    instance_work.reserve(design.netlistStorage().instanceCount());
    size_t instance_routing_count = 0;
    size_t instance_cut_count = 0;

    design.netlistStorage().forEachInstance([&](const auto, const auto& instance, const auto instance_pins) {
      if (instance.placement_status == eccdb::DesignPlacementStatus::kUnplaced)
        return;
      const auto& obs_geometry = obs_geometry_cache.get(instance.master, instance.orientation,
                                                        [&] { return build_obs_geometry(instance.master, instance.orientation); });
      InstanceObstacleWork work{.master = instance.master,
                                .origin = instance.origin,
                                .orientation = instance.orientation,
                                .pins = instance_pins,
                                .routing_offset = instance_routing_count,
                                .routing_count = obs_geometry.obstacle_routing.size(),
                                .cut_offset = instance_cut_count,
                                .cut_count = obs_geometry.obstacle_cut.size()};
      for (const auto pin_id : instance_pins) {
        const auto& pin = entities.instance_pins.get(pin_id);
        const auto& term = entities.master_terms.get(pin.master_term.entity());
        if (term.ports.empty()) {
          continue;
        }
        // This serial traversal sees every instance pin.  Populate the cache
        // here so the later OpenMP net loop performs const lookups only.
        const auto& term_geometry = term_geometry_cache.get(pin.master_term, instance.orientation,
                                                            [&] { return build_term_geometry(pin.master_term, instance.orientation); });
        if (!netIsSkipping(design, entities, instancePinNet(pin), skip_cache, false)) {
          continue;
        }
        work.routing_count += term_geometry.obstacle_routing.size();
        work.cut_count += term_geometry.obstacle_cut.size();
      }
      instance_routing_count += work.routing_count;
      instance_cut_count += work.cut_count;
      instance_work.push_back(work);
    });
    // The geometry cache is complete. Build pins before folding reachable
    // fixed metal into their access shapes.
    wrapNets(database, design, physical, entities, layers, skip_cache, term_geometry_cache);
    std::vector<Obstacle> trailing_routing_obstacles;
    std::vector<Obstacle> trailing_cut_obstacles;
    ObstacleSink sink{trailing_routing_obstacles, trailing_cut_obstacles, layers};

    std::vector<std::pair<size_t, size_t>> via_landings;
    const auto append_via_obstacle = [&](const eccdb::PhysicalViaPlacement& via) {
      const auto first = sink.routing.size();
      const auto shapes = resolveViaShapes(physical, via);
      for (const auto& shape : shapes.routing)
        appendObstacle(sink, shape);
      for (const auto& shape : shapes.cut)
        appendObstacle(sink, shape);
      if (sink.owner >= 0 && first < sink.routing.size())
        via_landings.emplace_back(first, sink.routing.size());
    };
    const auto append_net_obstacles = [&](eccdb::DesignNetId net, bool special) {
      const auto* info = special ? nullptr : skip_cache.find(net);
      sink.owner = info ? info->owner : -1;
      const bool dirty = !special && eco_dirty_nets && eco_dirty_nets->contains(design.netlistStorage().net(net).name);
      const auto first = sink.routing.size();
      via_landings.clear();
      physical.design().routingStorage().forEachNetWireShape(net, [&](auto, const auto& wire, auto shape_id, const auto& shape, const auto*) {
        // Even a skipped dirty net loses its stale routes at ECO writeback.
        if ((dirty || sink.owner >= 0) && wire.status != eccdb::DesignWireStatus::kFixed && wire.status != eccdb::DesignWireStatus::kCover)
          return;
        const auto layer = eccdb::TechLayerId{shape.layer.entity()};
        if (std::holds_alternative<eccdb::DesignRouteSegment>(shape.geometry)) {
          appendObstacle(sink, layer, physical.design().routingStorage().shapeBoundingBox(shape_id));
        } else if (const auto* via = std::get_if<eccdb::DesignRouteVia>(&shape.geometry)) {
          eccdb::forEachRouteViaPlacement(*via, append_via_obstacle);
        } else if (const auto* patch = std::get_if<eccdb::DesignRoutePatch>(&shape.geometry)) {
          appendObstacle(sink, layer, patch->rectangle);
        }
      });
      physical.design().routingStorage().forEachNetGeometry(
          net, {.rectangle = [&](const auto& rect) { appendObstacle(sink, eccdb::TechLayerId{rect.layer.entity()}, rect.rectangle); },
                .polygon =
                    [&](const auto& polygon) {
                      for (const auto& rect : eccdb::decomposePolygonToRectangles(polygon.points)) {
                        appendObstacle(sink, eccdb::TechLayerId{polygon.layer.entity()}, rect);
                      }
                    },
                .via =
                    [&](const auto& via) {
                      for (const auto origin : via.origins) {
                        append_via_obstacle(
                            {.tech_via = via.tech_via, .design_via = via.design_via, .origin = origin, .orientation = via.orientation});
                      }
                    }});
      if (sink.owner >= 0 && first < sink.routing.size())
        extendPinAccess(database.get_net_list()[sink.owner], sink.routing, first, via_landings);
      sink.owner = -1;
    };
    physical.forEachSpecialNet([&](auto net, const auto&) { append_net_obstacles(net, true); });
    physical.forEachRegularNet([&](auto net, const auto&) { append_net_obstacles(net, false); });

    design.netlistStorage().forEachBlockTerm([&](const auto, const auto& io_pin) {
      if (!netIsSkipping(design, entities, ioPinNet(io_pin), skip_cache, false)) {
        return;
      }
      for (const auto block_pin_id : io_pin.pins) {
        const auto& block_pin = entities.block_pins.get(block_pin_id.entity());
        if (block_pin.placement_status == eccdb::DesignPlacementStatus::kUnplaced
            && (block_pin.flags & eccdb::DesignBlockPinFlag::kHasPlacement) == 0) {
          continue;
        }
        physical.forEachBlockPinGeometry(block_pin_id,
                                         {.rectangle = [&](const auto& rect) { appendObstacle(sink, rect.layer, rect.rectangle); },
                                          .polygon =
                                              [&](const auto& polygon) {
                                                for (const auto& rect : eccdb::decomposePolygonToRectangles(polygon.points))
                                                  appendObstacle(sink, polygon.layer, rect);
                                              },
                                          .via = append_via_obstacle});
      }
    });

    physical.forEachRoutingBlockage([&](const auto blockage_id, const auto&) {
      physical.forEachRoutingBlockageGeometry(
          blockage_id, eccdb::PhysicalGeometryVisitor{
                           .rectangle = [&](const eccdb::PhysicalLayerRect& shape) { appendObstacle(sink, shape.layer, shape.rectangle); },
                           .polygon =
                               [&](const eccdb::PhysicalLayerPolygon& shape) {
                                 for (const auto& rect : eccdb::decomposePolygonToRectangles(shape.points)) {
                                   appendObstacle(sink, shape.layer, rect);
                                 }
                               }});
    });
    routing_obstacle_list.reserve(instance_routing_count + trailing_routing_obstacles.size());
    cut_obstacle_list.reserve(instance_cut_count + trailing_cut_obstacles.size());
    routing_obstacle_list.resize(instance_routing_count);
    cut_obstacle_list.resize(instance_cut_count);
    const auto routing_span = std::span<Obstacle>{routing_obstacle_list};
    const auto cut_span = std::span<Obstacle>{cut_obstacle_list};
#pragma omp parallel for schedule(static)
    for (size_t index = 0; index < instance_work.size(); ++index) {
      const auto& work = instance_work[index];
      FixedObstacleSink instance_sink(routing_span.subspan(work.routing_offset, work.routing_count),
                                      cut_span.subspan(work.cut_offset, work.cut_count));
      instance_sink.append(obs_geometry_cache.at(work.master, work.orientation), work.origin);
      for (const auto pin_id : work.pins) {
        const auto& pin = entities.instance_pins.get(pin_id);
        const auto& term = entities.master_terms.get(pin.master_term.entity());
        if (term.ports.empty() || !netIsSkipping(design, entities, instancePinNet(pin), skip_cache, false)) {
          continue;
        }
        instance_sink.append(term_geometry_cache.at(pin.master_term, work.orientation), work.origin);
      }
    }
    std::vector<Obstacle> derived_macro_obstacles;
    for (const auto& work : instance_work) {
      const auto& master = entities.masters.get(work.master.entity());
      if (!isBlockMaster(master.type) || active_routing_layer_indices.empty()) {
        continue;
      }

      const auto body = placedMasterBounds(work.origin, work.orientation, master.width, master.height);
      std::vector<std::vector<eccdb::Rect>> obstacles_by_layer(static_cast<size_t>(layers.routingCount()));
      std::vector<int32_t> x_coordinates{body.ll_x, body.ur_x};
      std::vector<int32_t> y_coordinates{body.ll_y, body.ur_y};
      const auto& obs_geometry = obs_geometry_cache.at(work.master, work.orientation);
      for (const auto& shape : obs_geometry.routing) {
        if (shape.index == nullptr || !shape.index->routing
            || std::ranges::find(active_routing_layer_indices, shape.index->wrap_idx) == active_routing_layer_indices.end()) {
          continue;
        }
        const auto placed = shape.rect.offset(work.origin.x, work.origin.y);
        if (!body.intersects(placed, false)) {
          continue;
        }
        const eccdb::Rect overlap{.ll_x = std::max(body.ll_x, placed.ll_x),
                                  .ll_y = std::max(body.ll_y, placed.ll_y),
                                  .ur_x = std::min(body.ur_x, placed.ur_x),
                                  .ur_y = std::min(body.ur_y, placed.ur_y)};
        obstacles_by_layer[static_cast<size_t>(shape.index->wrap_idx)].push_back(overlap);
        x_coordinates.push_back(overlap.ll_x);
        x_coordinates.push_back(overlap.ur_x);
        y_coordinates.push_back(overlap.ll_y);
        y_coordinates.push_back(overlap.ur_y);
      }
      std::ranges::sort(x_coordinates);
      x_coordinates.erase(std::ranges::unique(x_coordinates).begin(), x_coordinates.end());
      std::ranges::sort(y_coordinates);
      y_coordinates.erase(std::ranges::unique(y_coordinates).begin(), y_coordinates.end());
      for (size_t x = 0; x + 1 < x_coordinates.size(); ++x) {
        for (size_t y = 0; y + 1 < y_coordinates.size(); ++y) {
          const eccdb::Rect tile{
              .ll_x = x_coordinates[x], .ll_y = y_coordinates[y], .ur_x = x_coordinates[x + 1], .ur_y = y_coordinates[y + 1]};
          int32_t available_layer = -1;
          int32_t available_count = 0;
          for (const int32_t layer_idx : active_routing_layer_indices) {
            const auto& layer_obstacles = obstacles_by_layer[static_cast<size_t>(layer_idx)];
            const bool blocked
                = std::ranges::any_of(layer_obstacles, [&](const eccdb::Rect obstacle) { return tile.intersects(obstacle, false); });
            if (!blocked) {
              available_layer = layer_idx;
              ++available_count;
            }
          }
          if (available_count == 1) {
            derived_macro_obstacles.push_back(makeObstacle(tile.ll_x, tile.ll_y, tile.ur_x, tile.ur_y, available_layer));
          }
        }
      }
    }
    routing_obstacle_list.reserve(routing_obstacle_list.size() + derived_macro_obstacles.size() + trailing_routing_obstacles.size());
    routing_obstacle_list.insert(routing_obstacle_list.end(), std::make_move_iterator(derived_macro_obstacles.begin()),
                                 std::make_move_iterator(derived_macro_obstacles.end()));
    routing_obstacle_list.insert(routing_obstacle_list.end(), std::make_move_iterator(trailing_routing_obstacles.begin()),
                                 std::make_move_iterator(trailing_routing_obstacles.end()));
    cut_obstacle_list.insert(cut_obstacle_list.end(), std::make_move_iterator(trailing_cut_obstacles.begin()),
                             std::make_move_iterator(trailing_cut_obstacles.end()));
  }

  {
    auto& macro_list = database.get_macro_list();
    design.netlistStorage().forEachInstance([&](const auto, const auto& instance, const auto) {
      const auto& master = entities.masters.get(instance.master.entity());
      if (!isBlockMaster(master.type)) {
        return;
      }
      const auto body = placedMasterBounds(instance.origin, instance.orientation, master.width, master.height);
      const PlanarRect placement{body.ll_x, body.ll_y, body.ur_x, body.ur_y};
      const bool placed = instance.placement_status != eccdb::DesignPlacementStatus::kUnplaced;
      Macro macro;
      macro.set_inst_name(instance.name);
      macro.set_body_rect(placement);
      macro.set_placement_body_rect(placement);
      macro.set_is_placed(placed);
      macro_list.push_back(std::move(macro));
      if (placed) {
        if (const auto* obs = entities.master_obs.tryGet(instance.master.entity())) {
          appendMacroObs(database, instance, master, *obs, layers);
        }
      }
    });
  }
}

}  // namespace irt::eccdb_detail

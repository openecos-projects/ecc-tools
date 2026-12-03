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
#include "RTInterfaceEccdbReadDetail.h"

namespace irt::eccdb_detail {

namespace {

template <typename GeometryStorage, typename Function>
void forEachGeometryRect(const GeometryStorage& storage, std::span<const eccdb::GeometryShapeId> shapes, Function&& function)
{
  for (const auto shape : shapes) {
    const auto& metadata = storage.geometryRegistry().shape(shape);
    if (metadata.kind == eccdb::GeometryShapeKind::kRectangle) {
      std::invoke(function, storage.rectangle(shape).rectangle);
    } else if (metadata.kind == eccdb::GeometryShapeKind::kPolygon) {
      for (const auto& rect : eccdb::decomposePolygonToRectangles(storage.polygonPoints(shape))) {
        std::invoke(function, rect);
      }
    }
  }
}

struct ObstacleSink
{
  std::vector<Obstacle>& routing;
  std::vector<Obstacle>& cut;
  const EccdbLayerTable& layers;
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
eccdb::DesignNetId instancePinNet(const eccdb::DesignInstancePin& pin)
{
  return pin.net;
}

eccdb::DesignNetId ioPinNet(const eccdb::DesignIoPin& pin)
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

void finalizeCachedObstacleGeometry(CachedMasterGeometry& geometry)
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
  for (const auto& shape : geometry.routing) {
    append_routing(shape);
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
  std::span<const eccdb::DesignInstancePinId> pins;
  size_t routing_offset = 0;
  size_t routing_count = 0;
  size_t cut_offset = 0;
  size_t cut_count = 0;
};

}  // namespace

void wrapObstaclesAndMacros(Database& database, const Config& config, const eccdb::DesignStore& design, const eccdb::LibraryStore& library,
                            const eccdb::PhysicalDesignService& physical, const WrapperEntityTables& entities,
                            const EccdbLayerTable& layers, NetSkipCache& skip_cache,
                            OrientedGeometryCache<CachedMasterGeometry>& term_geometry_cache)
{
  auto& routing_layer_list = database.get_routing_layer_list();
  OrientedGeometryCache<CachedMasterGeometry> obs_geometry_cache;
  const auto build_obs_geometry = [&](eccdb::LibraryCellMasterId master_id, eccdb::DesignOrientation orientation) {
    CachedMasterGeometry geometry;
    const auto& master = entities.masters.get(master_id.entity());
    const int32_t width = static_cast<int32_t>(master.width);
    const int32_t height = static_cast<int32_t>(master.height);
    const auto* obs = entities.master_obs.tryGet(master_id.entity());
    if (obs != nullptr) {
      for (const auto& clause : obs->layer_clauses) {
        const auto* index = layers.find(clause.layer);
        if (index == nullptr) {
          continue;
        }
        forEachGeometryRect(library.geometryStorage(), clause.geometry, [&](const eccdb::Rect& rect) {
          LayeredRect shape{.layer = clause.layer, .rect = placeMasterRect(rect, {}, orientation, width, height), .index = index};
          if (index->cut) {
            geometry.cut.push_back(shape);
          } else {
            geometry.routing.push_back(shape);
          }
        });
      }
      for (const auto shape : obs->vias) {
        const auto& via = library.geometryRegistry().get<eccdb::LibraryViaPlacement>(shape);
        const auto placed = placeMasterPoint(via.origin, {}, orientation, width, height);
        auto shapes = resolveViaShapes(physical, {.tech_via = via.via, .origin = placed, .orientation = orientation});
        resolveCachedLayers(shapes, layers);
        geometry.vias.push_back(std::move(shapes));
      }
    }
    finalizeCachedObstacleGeometry(geometry);
    return geometry;
  };
  const auto build_term_geometry = [&](eccdb::LibraryMasterTermId term_id, eccdb::DesignOrientation orientation) {
    CachedMasterGeometry geometry;
    const auto& term = entities.master_terms.get(term_id.entity());
    const auto& master = entities.masters.get(term.master.entity());
    const int32_t width = static_cast<int32_t>(master.width);
    const int32_t height = static_cast<int32_t>(master.height);
    for (const auto port_id : term.ports) {
      const auto& port = entities.master_ports.get(port_id.entity());
      for (const auto& clause : port.layer_clauses) {
        const auto* index = layers.find(clause.layer);
        if (index == nullptr) {
          continue;
        }
        forEachGeometryRect(library.geometryStorage(), clause.geometry, [&](const eccdb::Rect& rect) {
          LayeredRect shape{.layer = clause.layer, .rect = placeMasterRect(rect, {}, orientation, width, height), .index = index};
          if (index->cut) {
            geometry.cut.push_back(shape);
          } else {
            geometry.routing.push_back(shape);
          }
        });
      }
      for (const auto shape : port.vias) {
        const auto& via = library.geometryRegistry().get<eccdb::LibraryViaPlacement>(shape);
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
    std::vector<Obstacle> trailing_routing_obstacles;
    std::vector<Obstacle> trailing_cut_obstacles;
    ObstacleSink sink{trailing_routing_obstacles, trailing_cut_obstacles, layers};

    const auto append_via_obstacle = [&](const eccdb::PhysicalViaPlacement& via) {
      const auto shapes = resolveViaShapes(physical, via);
      for (const auto& shape : shapes.routing)
        appendObstacle(sink, shape);
      for (const auto& shape : shapes.cut)
        appendObstacle(sink, shape);
    };
    const auto append_net_obstacles = [&](eccdb::DesignNetId net, bool special) {
      physical.forEachNetWireShape(net, [&](auto, const auto& wire, auto shape_id, const auto& shape, const auto*) {
        // The router replaces ordinary regular routes. Fixed and cover wires
        // retain physical authority when projecting obstacles.
        if (!special && wire.status != eccdb::DesignWireStatus::kFixed && wire.status != eccdb::DesignWireStatus::kCover)
          return;
        const auto layer = eccdb::TechLayerId{shape.layer.entity()};
        if (std::holds_alternative<eccdb::DesignRouteSegment>(shape.geometry)) {
          appendObstacle(sink, layer, physical.routeShapeBounds(shape_id));
        } else if (const auto* via = std::get_if<eccdb::DesignRouteVia>(&shape.geometry)) {
          eccdb::forEachRouteViaPlacement(*via, append_via_obstacle);
        } else if (const auto* patch = std::get_if<eccdb::DesignRoutePatch>(&shape.geometry)) {
          appendObstacle(sink, layer, patch->rectangle);
        }
      });
      if (!special)
        return;
      physical.forEachNetGeometry(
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
    };
    physical.forEachSpecialNet([&](auto net, const auto&) { append_net_obstacles(net, true); });
    physical.forEachRegularNet([&](auto net, const auto&) { append_net_obstacles(net, false); });

    design.netlistStorage().forEachIoPin([&](const auto, const auto& io_pin) {
      if (!netIsSkipping(design, entities, ioPinNet(io_pin), skip_cache, false)) {
        return;
      }
      for (const auto block_pin_id : io_pin.pins) {
        const auto& block_pin = entities.block_pins.get(block_pin_id.entity());
        if (block_pin.placement_status == eccdb::DesignPlacementStatus::kUnplaced
            && (block_pin.flags & eccdb::DesignIoPinPortFlag::kHasPlacement) == 0) {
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
      const bool is_block = master.type == eccdb::LibraryCellMasterType::kBlock
                            || master.type == eccdb::LibraryCellMasterType::kBlockBlackbox
                            || master.type == eccdb::LibraryCellMasterType::kBlockSoft;
      if (!is_block || active_routing_layer_indices.empty()) {
        continue;
      }

      const auto body = placeMasterRect(
          eccdb::Rect{.ll_x = 0, .ll_y = 0, .ur_x = static_cast<int32_t>(master.width), .ur_y = static_cast<int32_t>(master.height)},
          work.origin, work.orientation, static_cast<int32_t>(master.width), static_cast<int32_t>(master.height));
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
      if (instance.placement_status == eccdb::DesignPlacementStatus::kUnplaced)
        return;
      const auto& master = entities.masters.get(instance.master.entity());
      if (master.type != eccdb::LibraryCellMasterType::kBlock && master.type != eccdb::LibraryCellMasterType::kBlockBlackbox
          && master.type != eccdb::LibraryCellMasterType::kBlockSoft) {
        return;
      }
      const auto body = placeMasterRect(
          eccdb::Rect{.ll_x = 0, .ll_y = 0, .ur_x = static_cast<int32_t>(master.width), .ur_y = static_cast<int32_t>(master.height)},
          instance.origin, instance.orientation, static_cast<int32_t>(master.width), static_cast<int32_t>(master.height));
      Macro macro;
      macro.set_inst_name(instance.name);
      macro.set_body_rect(PlanarRect{body.ll_x, body.ll_y, body.ur_x, body.ur_y});
      macro_list.push_back(std::move(macro));
    });
  }
}

}  // namespace irt::eccdb_detail

// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "MetalFillEccdb.h"

#include <algorithm>
#include <any>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <span>
#include <utility>
#include <vector>

#include <boost/geometry.hpp>
#include <boost/geometry/geometries/box.hpp>
#include <boost/geometry/geometries/point.hpp>
#include <boost/geometry/index/predicates.hpp>
#include <boost/geometry/index/rtree.hpp>

#include "MetalFillKernel.hpp"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/fill/model/FillComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "service/fill/FillService.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/geometry/RouteViaArray.h"
#include "tech/TechStore.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/routing_layer/model/RoutingRuleComponents.h"
#include "tech/routing_layer/storage/RoutingLayerStorage.h"

namespace imj {
namespace {

using IndexPoint = boost::geometry::model::point<int32_t, 2, boost::geometry::cs::cartesian>;
using IndexBox = boost::geometry::model::box<IndexPoint>;
using IndexValue = std::pair<IndexBox, std::size_t>;
using OccupancyIndex = boost::geometry::index::rtree<IndexValue, boost::geometry::index::quadratic<16>>;

struct MetalFillLayer
{
  eccdb::TechRoutingLayerId id;
  std::string name;
  uint32_t sequence_index = 0;
  const eccdb::TechRoutingLayer* routing = nullptr;
};

struct LayerSnapshot
{
  std::vector<MetalFillOccupancy> occupancies;
  OccupancyIndex index;
};

[[nodiscard]] std::string configString(const std::map<std::string, std::any>& config, std::string_view key)
{
  const auto found = config.find(std::string{key});
  if (found == config.end()) {
    return {};
  }
  if (const auto* value = std::any_cast<std::string>(&found->second); value != nullptr) {
    return *value;
  }
  throw std::invalid_argument("iMJ metal fill option '" + std::string{key} + "' must be a string");
}

[[nodiscard]] int32_t effectiveWidth(const eccdb::TechRoutingLayer& layer)
{
  return layer.min_width > 0 ? layer.min_width : layer.width;
}

[[nodiscard]] int32_t ceilDivPositive(int64_t dividend, int32_t divisor)
{
  if (dividend <= 0 || divisor <= 0) {
    return 0;
  }
  const auto result = (dividend - 1) / divisor + 1;
  if (result > std::numeric_limits<int32_t>::max()) {
    throw std::overflow_error("iMJ metal fill minimum wire length exceeds int32");
  }
  return static_cast<int32_t>(result);
}

[[nodiscard]] int32_t minimumArea(const eccdb::TechRoutingLayerStorage& storage, eccdb::TechRoutingLayerId layer,
                                  const eccdb::TechRoutingLayer& routing)
{
  int64_t area = routing.area > 0 ? routing.area : 0;
  for (const auto rule_id : storage.minEncloseAreaRules(layer)) {
    const auto& rule = storage.rule(rule_id);
    if (rule.area > 0 && (area == 0 || rule.area < area)) {
      area = rule.area;
    }
  }
  if (area > std::numeric_limits<int32_t>::max()) {
    throw std::overflow_error("iMJ metal fill minimum area exceeds legacy planner range");
  }
  return static_cast<int32_t>(area);
}

[[nodiscard]] int32_t maximumSpacing(const eccdb::TechRoutingLayerStorage& storage, eccdb::TechRoutingLayerId layer)
{
  int32_t spacing = 0;
  for (const auto rule_id : storage.spacingRules(layer)) {
    spacing = std::max(spacing, storage.rule(rule_id).min_spacing);
  }
  for (const auto rule_id : storage.prlSpacingTableRules(layer)) {
    for (const auto value : storage.prlSpacingTableCells(rule_id)) {
      spacing = std::max(spacing, value);
    }
  }
  return std::max(spacing, 0);
}

[[nodiscard]] IndexBox indexBox(const MIRect& rectangle) noexcept
{
  return IndexBox{IndexPoint{rectangle.get_ll_x(), rectangle.get_ll_y()}, IndexPoint{rectangle.get_ur_x(), rectangle.get_ur_y()}};
}

[[nodiscard]] MIRect toMIRect(eccdb::Rect rectangle) noexcept
{
  rectangle = rectangle.normalized();
  return MIRect{rectangle.ll_x, rectangle.ll_y, rectangle.ur_x, rectangle.ur_y};
}

class EccdbMetalFillSource final : public MetalFillSource
{
 public:
  EccdbMetalFillSource(eccdb::DatabaseContext& context, eccdb::Rect die, std::vector<MetalFillLayer> layers)
      : _context(context), _die(die.normalized()), _physical(context)
  {
    for (auto& layer : layers) {
      _occupancies.try_emplace(layer.id.packed());
      _layers.emplace(layer.name, std::move(layer));
    }
  }

  [[nodiscard]] std::vector<MetalFillOccupancy> query(const MILayer& mi_layer, const MIRect& region) const override
  {
    const auto& snapshot = snapshotFor(mi_layer.get_layer_name());
    std::vector<IndexValue> matches;
    snapshot.index.query(boost::geometry::index::intersects(indexBox(region)), std::back_inserter(matches));

    std::vector<MetalFillOccupancy> result;
    result.reserve(matches.size());
    for (const auto& [unused, index] : matches) {
      result.push_back(snapshot.occupancies[index]);
    }
    return result;
  }

  [[nodiscard]] int32_t spacing(const MILayer& mi_layer, int32_t wire_width, int32_t parallel_length) const override
  {
    const auto& descriptor = layerFor(mi_layer.get_layer_name());
    const auto& storage = _context.technology()->routingLayerStorage();
    int32_t default_spacing = 0;
    for (const auto rule_id : storage.spacingRules(descriptor.id)) {
      const auto& rule = storage.rule(rule_id);
      if (rule.type == eccdb::TechRoutingSpacingType::kDefault
          || (rule.type == eccdb::TechRoutingSpacingType::kRange && rule.min_width <= wire_width && wire_width <= rule.max_width)) {
        default_spacing = std::max(default_spacing, rule.min_spacing);
      }
    }

    int32_t prl_spacing = 0;
    for (const auto rule_id : storage.prlSpacingTableRules(descriptor.id)) {
      prl_spacing = std::max(prl_spacing, storage.prlSpacingFor(rule_id, wire_width, wire_width, std::max(parallel_length, 0)));
    }
    return std::max(default_spacing, prl_spacing);
  }

 private:
  [[nodiscard]] const MetalFillLayer& layerFor(const std::string& name) const
  {
    const auto found = _layers.find(name);
    if (found == _layers.end()) {
      throw std::logic_error("iMJ metal-fill source has no routing layer named '" + name + "'");
    }
    return found->second;
  }

  [[nodiscard]] const LayerSnapshot& snapshotFor(const std::string& name) const
  {
    const auto found = _snapshots.find(name);
    if (found != _snapshots.end()) {
      return found->second;
    }

    collectOccupancy();
    const auto& descriptor = layerFor(name);
    LayerSnapshot snapshot;
    snapshot.occupancies = std::move(_occupancies.at(descriptor.id.packed()));
    std::vector<IndexValue> entries;
    entries.reserve(snapshot.occupancies.size());
    for (std::size_t index = 0; index < snapshot.occupancies.size(); ++index) {
      entries.emplace_back(indexBox(snapshot.occupancies[index].bounds), index);
    }
    snapshot.index = OccupancyIndex{entries.begin(), entries.end()};
    const auto [inserted, success] = _snapshots.emplace(name, std::move(snapshot));
    static_cast<void>(success);
    return inserted->second;
  }

  // Collect source geometry once across the selected layers. The planner
  // builds a tree only when it first queries a layer.
  void collectOccupancy() const
  {
    if (_occupancy_collected) {
      return;
    }
    const auto append = [this](eccdb::TechLayerId layer, eccdb::Rect bounds, bool require_die_intersection) {
      const auto target = _occupancies.find(layer.packed());
      if (target == _occupancies.end()) {
        return;
      }
      bounds = bounds.normalized();
      if (bounds.hasArea() && (!require_die_intersection || bounds.intersects(_die))) {
        target->second.push_back({.bounds = toMIRect(bounds), .contributes_density = true, .blocks_fill = true});
      }
    };
    const auto append_polygon = [&](eccdb::TechLayerId layer, std::span<const eccdb::Point> points, bool require_die_intersection) {
      if (!points.empty()) {
        append(layer, eccdb::pointBounds(points), require_die_intersection);
      }
    };
    const auto visitor_for = [&](bool require_die_intersection) -> eccdb::PhysicalGeometryVisitor {
      return {
          .rectangle = [&, require_die_intersection](const auto& shape) { append(shape.layer, shape.rectangle, require_die_intersection); },
          .polygon = [&, require_die_intersection](const auto& shape) { append_polygon(shape.layer, shape.points, require_die_intersection); }};
    };
    // Via primitives may extend past the die edge and still impose spacing.
    const auto expanded_via = visitor_for(false);
    const auto append_via = [&](const eccdb::PhysicalViaPlacement& via) {
      eccdb::visitViaPlacement(_physical, via, expanded_via);
    };

    const auto collect_net = [&](eccdb::DesignNetId net, const eccdb::DesignNet&) {
      _physical.design().routingStorage().forEachNetWireShape(net, [&](auto, const auto&, auto id, const auto& shape, const auto*) {
        if (const auto* via = std::get_if<eccdb::DesignRouteVia>(&shape.geometry)) {
          eccdb::forEachRouteViaPlacement(*via, append_via);
          return;
        }
        const auto layer = eccdb::TechLayerId{shape.layer.entity()};
        if (!_occupancies.contains(layer.packed())) {
          return;
        }
        if (std::holds_alternative<eccdb::DesignRouteSegment>(shape.geometry)) {
          append(layer, _physical.design().routingStorage().shapeBoundingBox(id), true);
        } else if (const auto* patch = std::get_if<eccdb::DesignRoutePatch>(&shape.geometry)) {
          append(layer, patch->rectangle, true);
        }
      });
      _physical.design().routingStorage().forEachNetGeometry(net, {
          .rectangle = [&](const auto& shape) { append(eccdb::TechLayerId{shape.layer.entity()}, shape.rectangle, true); },
          .polygon = [&](const auto& shape) { append_polygon(eccdb::TechLayerId{shape.layer.entity()}, shape.points, true); },
          .via = [&](const auto& via) {
            for (const auto origin : via.origins) {
              append_via({.tech_via = via.tech_via, .design_via = via.design_via, .origin = origin, .orientation = via.orientation});
            }
          }});
    };
    _physical.forEachRegularNet(collect_net);
    _physical.forEachSpecialNet(collect_net);

    auto design_geometry = visitor_for(true);
    design_geometry.via = append_via;
    _physical.forEachBlockTerm([&](eccdb::DesignBlockTermId term, const auto&) {
      _physical.forEachIoPinGeometry(term, design_geometry);
    });
    _physical.forEachRoutingBlockage([&](eccdb::DesignBlockageId id, const auto& blockage) {
      if (_occupancies.contains(blockage.layer.packed())) {
        _physical.forEachRoutingBlockageGeometry(id, design_geometry);
      }
    });
    const auto& fills = std::as_const(_context).design().fillStorage();
    for (const auto id : fills.fills()) {
      const auto& fill = fills.fill(id);
      if (fill.isVia()) {
        for (const auto origin : fill.origins) {
          append_via({.tech_via = fill.tech_via, .design_via = fill.design_via, .origin = origin});
        }
      } else if (_occupancies.contains(fill.layer.packed())) {
        for (const auto rectangle : fill.geometry.rects) {
          append(fill.layer, rectangle, true);
        }
        for (const auto& polygon : fill.geometry.polygons) {
          append_polygon(fill.layer, polygon.points, true);
        }
      }
    }

    auto instance_geometry = visitor_for(false);
    instance_geometry.via = append_via;
    _physical.forEachInstance([&](eccdb::DesignInstanceId instance, const eccdb::DesignInstance&,
                                  std::span<const eccdb::DesignInstanceTermId> terms) {
      if (!_physical.isPlaced(instance)) {
        return;
      }
      for (const auto term : terms) {
        _physical.forEachPlacedInstancePinGeometry(term, instance_geometry);
      }
      _physical.forEachPlacedMasterObstructionGeometry(instance, instance_geometry);
    });
    _occupancy_collected = true;
  }

  eccdb::DatabaseContext& _context;
  eccdb::Rect _die;
  eccdb::PhysicalDesignService _physical;
  std::map<std::string, MetalFillLayer, std::less<>> _layers;
  mutable std::map<std::string, LayerSnapshot, std::less<>> _snapshots;
  mutable std::map<uint64_t, std::vector<MetalFillOccupancy>> _occupancies;
  mutable bool _occupancy_collected = false;
};

[[nodiscard]] std::pair<int32_t, int32_t> preferredTrack(const eccdb::PhysicalDesignService& physical,
                                                          const MetalFillLayer& descriptor, bool horizontal)
{
  const auto axis = horizontal ? eccdb::DesignAxis::kY : eccdb::DesignAxis::kX;
  std::optional<std::pair<uint64_t, std::pair<int32_t, int32_t>>> selected;
  physical.design().floorplanStorage().forEachTrackGrid(descriptor.id, [&](eccdb::DesignTrackGridId id, const eccdb::DesignTrackGrid& grid) {
    if (grid.axis != axis || grid.step <= 0) {
      return;
    }
    const auto candidate = std::make_pair(grid.start, grid.step);
    if (!selected.has_value() || id.packed() < selected->first) {
      selected = std::make_pair(id.packed(), candidate);
    }
  });
  if (selected.has_value()) {
    return selected->second;
  }
  return horizontal ? std::make_pair(descriptor.routing->offset_y, descriptor.routing->pitch_y)
                    : std::make_pair(descriptor.routing->offset_x, descriptor.routing->pitch_x);
}

[[nodiscard]] MILayer buildLayer(const eccdb::PhysicalDesignService& physical, const eccdb::TechRoutingLayerStorage& storage,
                                 const MetalFillLayer& descriptor)
{
  const auto& routing = *descriptor.routing;
  const auto width = effectiveWidth(routing);
  if (width <= 0) {
    throw std::invalid_argument("iMJ metal fill requires a positive routing width on " + descriptor.name);
  }
  const bool horizontal = routing.direction == eccdb::TechRoutingDirection::kHorizontal;
  if (!horizontal && routing.direction != eccdb::TechRoutingDirection::kVertical) {
    throw std::invalid_argument("iMJ metal fill supports only horizontal or vertical routing layer " + descriptor.name);
  }
  const auto [track_start, track_pitch] = preferredTrack(physical, descriptor, horizontal);
  if (track_pitch <= 0) {
    throw std::invalid_argument("iMJ metal fill requires routing tracks or a positive preferred pitch on " + descriptor.name);
  }

  MILayer result;
  result.set_layer_name(descriptor.name);
  result.set_geometry_layer_idx(static_cast<int32_t>(descriptor.sequence_index));
  result.set_is_horizontal(horizontal);
  result.set_wire_width(width);
  result.set_min_wire_length(std::max(width, ceilDivPositive(minimumArea(storage, descriptor.id, routing), width)));
  result.set_track_start(track_start);
  result.set_track_pitch(track_pitch);
  result.set_max_spacing(maximumSpacing(storage, descriptor.id));
  return result;
}

}  // namespace

void insertMetalEccdb(eccdb::DatabaseContext& context, std::map<std::string, std::any>& config)
{
  if (context.technology() == nullptr) {
    throw std::logic_error("iMJ metal fill requires a complete EccDB technology context");
  }

  eccdb::PhysicalDesignService physical{context};
  if (!physical.hasDieArea()) {
    throw std::invalid_argument("iMJ metal fill requires a die area");
  }
  const auto die = physical.dieBounds().normalized();
  if (die.ll_x >= die.ur_x || die.ll_y >= die.ur_y) {
    throw std::invalid_argument("iMJ metal fill requires a non-empty die area");
  }
  const auto dbu = physical.databaseUnitsPerMicron();
  if (dbu <= 0) {
    throw std::invalid_argument("iMJ metal fill requires a positive DBU-per-micron");
  }

  std::vector<MetalFillLayer> all_layers;
  physical.forEachRoutingLayer([&](eccdb::TechRoutingLayerId id, uint32_t sequence_index, uint32_t,
                                   const eccdb::TechLayerInfo& info, const eccdb::TechRoutingLayer& routing) {
    all_layers.push_back(MetalFillLayer{.id = id, .name = info.name, .sequence_index = sequence_index, .routing = &routing});
  });
  if (all_layers.empty()) {
    throw std::invalid_argument("iMJ metal fill requires at least one routing layer");
  }

  const auto min_name = configString(config, "-min_fill_layer");
  const auto max_name = configString(config, "-max_fill_layer");
  const auto layerIndex = [&](const std::string& name, bool minimum) {
    if (name.empty()) {
      return minimum ? 0 : static_cast<int32_t>(all_layers.size()) - 1;
    }
    for (int32_t index = 0; index < static_cast<int32_t>(all_layers.size()); ++index) {
      if (all_layers[static_cast<std::size_t>(index)].name == name) {
        return index;
      }
    }
    throw std::invalid_argument("iMJ metal fill layer is not a routing layer: " + name);
  };
  const auto min_index = layerIndex(min_name, true);
  const auto max_index = layerIndex(max_name, false);
  if (min_index > max_index) {
    throw std::invalid_argument("iMJ metal fill layer range is invalid");
  }
  std::vector<MetalFillLayer> selected_layers;
  selected_layers.reserve(static_cast<std::size_t>(max_index - min_index + 1));
  for (int32_t index = min_index; index <= max_index; ++index) {
    selected_layers.push_back(all_layers[static_cast<std::size_t>(index)]);
  }

  const auto& storage = context.technology()->routingLayerStorage();
  MIModel model;
  MIComParam parameters{100.0, 50.0, 0.10, 0.80};
  parameters.set_min_fill_layer(selected_layers.front().name);
  parameters.set_max_fill_layer(selected_layers.back().name);
  model.set_mi_com_param(parameters);
  model.set_die(MIRect{die.ll_x, die.ll_y, die.ur_x, die.ur_y});
  model.set_micron_dbu(dbu);
  model.set_manufacture_grid(std::max(physical.manufacturingGrid().value_or(1), 1));

  std::vector<MILayer> model_layers;
  model_layers.reserve(selected_layers.size());
  for (const auto& layer : selected_layers) {
    model_layers.push_back(buildLayer(physical, storage, layer));
  }
  model.set_mi_layer_list(model_layers);

  // The source enumerates native geometry and uses its layer-local R-trees
  // for repeated density and track queries.
  EccdbMetalFillSource source{context, die, selected_layers};
  MetalFillKernel::build(model, source);

  eccdb::FillService edits{context};
  std::vector<eccdb::DesignFillId> created;
  try {
    for (std::size_t index = 0; index < model.get_mi_layer_list().size(); ++index) {
      const auto& planned = model.get_mi_layer_list()[index];
      if (planned.get_fill_rect_list().empty()) {
        continue;
      }
      eccdb::DesignFill input{.layer = eccdb::TechLayerId{selected_layers[index].id.entity()}};
      input.geometry.rects.reserve(planned.get_fill_rect_list().size());
      for (const auto& rectangle : planned.get_fill_rect_list()) {
        input.geometry.rects.push_back(eccdb::Rect{.ll_x = rectangle.get_ll_x(),
                                               .ll_y = rectangle.get_ll_y(),
                                               .ur_x = rectangle.get_ur_x(),
                                               .ur_y = rectangle.get_ur_y()});
      }
      created.push_back(edits.createFill(std::move(input)));
    }
  } catch (...) {
    for (auto it = created.rbegin(); it != created.rend(); ++it) {
      static_cast<void>(edits.destroyFill(*it));
    }
    throw;
  }
}

}  // namespace imj

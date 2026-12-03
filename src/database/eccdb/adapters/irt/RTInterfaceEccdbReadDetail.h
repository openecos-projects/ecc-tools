// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <entt/container/dense_map.hpp>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "Logger.hpp"
#include "RTInterfaceEccdbTechDetail.h"
#include "design/DesignStore.h"
#include "geometry/PolygonRectDecomposer.h"
#include "library/LibraryStore.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/geometry/RouteViaArray.h"

namespace irt {
class Config;
}

namespace irt::eccdb_detail {

// The EccDB database is immutable while wrapping.  These tables turn the
// repeated entity-id -> sparse-set lookup in the adapter into one contiguous
// entity-indexed load.  They are deliberately local to one wrap operation so
// no storage ownership or invalidation contract changes.
template <typename Component, typename Registry>
class EntityPointerTable
{
 public:
  using entity_type = typename Registry::entity_type;

  explicit EntityPointerTable(const Registry& registry)
  {
    const auto view = registry.template view<const Component>();
    size_t max_entity = 0;
    bool has_component = false;
    for (const auto entity : view) {
      has_component = true;
      max_entity = std::max(max_entity, static_cast<size_t>(entt::to_entity(entity)));
    }
    if (has_component) {
      _values.resize(max_entity + 1u, nullptr);
      view.each(
          [this](const auto entity, const Component& component) { _values[static_cast<size_t>(entt::to_entity(entity))] = &component; });
    }
  }

  [[nodiscard]] const Component* tryGet(entity_type entity) const noexcept
  {
    const auto index = static_cast<size_t>(entt::to_entity(entity));
    return index < _values.size() ? _values[index] : nullptr;
  }

  [[nodiscard]] const Component& get(entity_type entity) const
  {
    const auto* component = tryGet(entity);
    if (component == nullptr) {
      throw std::out_of_range("entity is missing from wrapper component table");
    }
    return *component;
  }

 private:
  std::vector<const Component*> _values;
};

// Build an immutable entity-slot view before wrapping. Term IDs retain their
// registry generation; only the entity slot addresses this import-time cache.
class InstancePinPointerTable
{
 public:
  explicit InstancePinPointerTable(const eccdb::DesignNetlistStorage& netlist)
  {
    netlist.forEachInstancePin([this](eccdb::DesignInstancePinId id, const eccdb::DesignInstancePin& pin) {
      const auto index = static_cast<std::size_t>(entt::to_entity(id.entity()));
      if (index >= _values.size()) {
        _values.resize(index + 1u);
      }
      _values[index] = &pin;
    });
  }

  [[nodiscard]] const eccdb::DesignInstancePin* tryGet(eccdb::DesignInstancePinId id) const noexcept
  {
    const auto index = static_cast<std::size_t>(entt::to_entity(id.entity()));
    return index < _values.size() ? _values[index] : nullptr;
  }

  // All caller IDs come from the immutable design's own pin lists, which were
  // used to populate this table.
  [[nodiscard]] const eccdb::DesignInstancePin& get(eccdb::DesignInstancePinId id) const noexcept
  {
    return *_values[static_cast<std::size_t>(entt::to_entity(id.entity()))];
  }

 private:
  std::vector<const eccdb::DesignInstancePin*> _values;
};

struct WrapperEntityTables
{
  template <typename DesignRegistry, typename LibraryRegistry>
  WrapperEntityTables(const eccdb::DesignNetlistStorage& netlist, const DesignRegistry& design_registry,
                      const LibraryRegistry& library_registry)
      : instance_pins(netlist),
        instances(design_registry),
        io_pins(design_registry),
        block_pins(design_registry),
        nets(design_registry),
        masters(library_registry),
        master_obs(library_registry),
        master_terms(library_registry),
        master_ports(library_registry)
  {
  }

  InstancePinPointerTable instance_pins;
  EntityPointerTable<eccdb::DesignInstance, eccdb::DesignRegistry::registry_type> instances;
  EntityPointerTable<eccdb::DesignIoPin, eccdb::DesignRegistry::registry_type> io_pins;
  EntityPointerTable<eccdb::DesignBlockPin, eccdb::DesignRegistry::registry_type> block_pins;
  EntityPointerTable<eccdb::DesignNet, eccdb::DesignRegistry::registry_type> nets;
  EntityPointerTable<eccdb::LibraryCellMaster, eccdb::LibraryRegistry::registry_type> masters;
  EntityPointerTable<eccdb::LibraryMasterObs, eccdb::LibraryRegistry::registry_type> master_obs;
  EntityPointerTable<eccdb::LibraryMasterTerm, eccdb::LibraryRegistry::registry_type> master_terms;
  EntityPointerTable<eccdb::LibraryMasterPort, eccdb::LibraryRegistry::registry_type> master_ports;
};

inline bool isPadMaster(eccdb::LibraryCellMasterType type)
{
  return type >= eccdb::LibraryCellMasterType::kPad && type <= eccdb::LibraryCellMasterType::kPadAreaIo;
}

inline void transformCoordinate(int32_t& x, int32_t& y, eccdb::DesignOrientation orient, eccdb::Point origin, int32_t width, int32_t height)
{
  switch (orient) {
    case eccdb::DesignOrientation::kN:
      return;
    case eccdb::DesignOrientation::kW: {
      const int32_t dx = x - origin.x;
      const int32_t dy = y - origin.y;
      x = -dy + height + origin.x;
      y = dx + origin.y;
      return;
    }
    case eccdb::DesignOrientation::kS: {
      const int32_t dx = x - origin.x;
      const int32_t dy = y - origin.y;
      x = -dx + width + origin.x;
      y = -dy + height + origin.y;
      return;
    }
    case eccdb::DesignOrientation::kE: {
      const int32_t dx = x - origin.x;
      const int32_t dy = y - origin.y;
      x = dy + origin.x;
      y = -dx + width + origin.y;
      return;
    }
    case eccdb::DesignOrientation::kFN: {
      const int32_t dx = x - origin.x;
      const int32_t dy = y - origin.y;
      x = -dx + width + origin.x;
      y = dy + origin.y;
      return;
    }
    case eccdb::DesignOrientation::kFS: {
      const int32_t dx = x - origin.x;
      const int32_t dy = y - origin.y;
      x = dx + origin.x;
      y = -dy + height + origin.y;
      return;
    }
    case eccdb::DesignOrientation::kFW: {
      const int32_t dx = x - origin.x;
      const int32_t dy = y - origin.y;
      x = dy + origin.x;
      y = dx + origin.y;
      return;
    }
    case eccdb::DesignOrientation::kFE: {
      const int32_t dx = x - origin.x;
      const int32_t dy = y - origin.y;
      x = -dy + height + origin.x;
      y = -dx + width + origin.y;
      return;
    }
  }
}

inline eccdb::Rect transformRect(eccdb::Rect rect, eccdb::DesignOrientation orient, eccdb::Point origin, int32_t width, int32_t height)
{
  int32_t ll_x = rect.ll_x;
  int32_t ll_y = rect.ll_y;
  int32_t ur_x = rect.ur_x;
  int32_t ur_y = rect.ur_y;
  transformCoordinate(ll_x, ll_y, orient, origin, width, height);
  transformCoordinate(ur_x, ur_y, orient, origin, width, height);
  return eccdb::Rect{
      .ll_x = std::min(ll_x, ur_x), .ll_y = std::min(ll_y, ur_y), .ur_x = std::max(ll_x, ur_x), .ur_y = std::max(ll_y, ur_y)};
}

inline eccdb::Rect placeMasterRect(eccdb::Rect local, eccdb::Point origin, eccdb::DesignOrientation orient, int32_t width, int32_t height)
{
  return transformRect(local.offset(origin.x, origin.y), orient, origin, width, height);
}

inline eccdb::Point placeMasterPoint(eccdb::Point local, eccdb::Point origin, eccdb::DesignOrientation orient, int32_t width,
                                     int32_t height)
{
  eccdb::Point placed{local.x + origin.x, local.y + origin.y};
  transformCoordinate(placed.x, placed.y, orient, origin, width, height);
  return placed;
}

struct LayeredRect
{
  eccdb::TechLayerId layer;
  eccdb::Rect rect;
  const EccdbLayerIndex* index = nullptr;
};

struct ViaShapes
{
  std::vector<LayeredRect> routing;
  std::vector<LayeredRect> cut;
};

inline ViaShapes resolveViaShapes(const eccdb::PhysicalDesignService& physical, const eccdb::PhysicalViaPlacement& via)
{
  ViaShapes shapes;
  const auto append = [&](eccdb::TechLayerId layer, eccdb::Rect rect) {
    auto& target = physical.layerKind(layer) == eccdb::GeometryLayerKind::kCut ? shapes.cut : shapes.routing;
    target.push_back({.layer = layer, .rect = rect});
  };
  eccdb::visitViaPlacement(physical, via,
                           {.rectangle = [&](const auto& shape) { append(shape.layer, shape.rectangle); },
                            .polygon =
                                [&](const auto& shape) {
                                  for (const auto& rect : eccdb::decomposePolygonToRectangles(shape.points))
                                    append(shape.layer, rect);
                                }});
  return shapes;
}

struct LayerBox
{
  LayeredRect shape;
};

template <typename Function>
void forEachViaRoutingBox(const ViaShapes& shapes, std::vector<LayerBox>& boxes, Function&& function)
{
  boxes.clear();
  for (const auto& shape : shapes.routing) {
    auto it = std::find_if(boxes.begin(), boxes.end(), [&](const auto& entry) { return entry.shape.layer == shape.layer; });
    if (it == boxes.end()) {
      boxes.push_back(LayerBox{shape});
    } else {
      it->shape.rect = it->shape.rect.united(shape.rect);
    }
  }
  for (const auto& box : boxes) {
    std::invoke(function, box.shape);
  }
}

struct NetSkipInfo
{
  bool skip = false;
  int32_t port_pin_count = 0;
};

struct NetSkipCache
{
  struct Entry
  {
    uint64_t packed = 0;
    NetSkipInfo info;
    bool valid = false;
  };

  std::vector<Entry> values;

  [[nodiscard]] const NetSkipInfo* find(eccdb::DesignNetId net) const noexcept
  {
    const auto entity = static_cast<size_t>(entt::to_entity(net.entity()));
    if (entity >= values.size() || !values[entity].valid || values[entity].packed != net.packed()) {
      return nullptr;
    }
    return &values[entity].info;
  }
};

inline NetSkipInfo analyzeNetSkip(const eccdb::DesignStore& design, const WrapperEntityTables& entities, eccdb::DesignNetId net)
{
  NetSkipInfo info;
  if (!net) {
    info.skip = true;
    return info;
  }
  const auto& design_registry = design.designRegistry().registry();
  const auto* io_pin_component = design_registry.try_get<const eccdb::DesignNetIoPins>(net.entity());
  const auto* instance_pin_component = design_registry.try_get<const eccdb::DesignNetInstancePins>(net.entity());
  const auto io_pins = io_pin_component == nullptr ? std::span<const eccdb::DesignIoPinId>{}
                                                   : std::span<const eccdb::DesignIoPinId>{io_pin_component->values};
  const auto instance_pins = instance_pin_component == nullptr
                                 ? std::span<const eccdb::DesignInstancePinId>{}
                                 : std::span<const eccdb::DesignInstancePinId>{instance_pin_component->values};
  const bool has_io_pin = io_pins.size() == 1;
  bool has_io_cell = false;
  if (instance_pins.size() == 1) {
    const auto& instance_pin = entities.instance_pins.get(instance_pins.front());
    const auto& instance = entities.instances.get(instance_pin.instance.entity());
    const auto& master = entities.masters.get(instance.master.entity());
    has_io_cell = isPadMaster(master.type);
  }
  if (has_io_pin && has_io_cell) {
    info.skip = true;
    return info;
  }

  for (const auto pin_id : instance_pins) {
    const auto& pin = entities.instance_pins.get(pin_id);
    if (entities.master_terms.get(pin.master_term.entity()).ports.empty()) {
      continue;
    }
    ++info.port_pin_count;
  }
  for (const auto pin_id : io_pins) {
    if (entities.io_pins.get(pin_id.entity()).pins.empty()) {
      continue;
    }
    ++info.port_pin_count;
  }
  info.skip = info.port_pin_count <= 1;
  return info;
}

inline bool netIsSkipping(const eccdb::DesignStore& design, const WrapperEntityTables& entities, eccdb::DesignNetId net,
                          NetSkipCache& cache, bool with_log)
{
  if (!net) {
    return true;
  }
  const auto* info = cache.find(net);
  if (info == nullptr) {
    const auto fallback = analyzeNetSkip(design, entities, net);
    if (with_log && fallback.port_pin_count >= 500) {
      RTLOG.warn(Loc::current(), "The ultra large net: ", design.netlistStorage().net(net).name, " has ", fallback.port_pin_count,
                 " pins!");
    }
    return fallback.skip;
  }
  if (with_log && info->port_pin_count >= 500) {
    RTLOG.warn(Loc::current(), "The ultra large net: ", design.netlistStorage().net(net).name, " has ", info->port_pin_count, " pins!");
  }
  return info->skip;
}

template <typename Geometry>
class OrientedGeometryCache
{
 public:
  template <typename Id, typename Builder>
  const Geometry& get(Id id, eccdb::DesignOrientation orientation, Builder&& builder)
  {
    auto& entries = _values[id.packed()];
    auto& entry = entries[static_cast<size_t>(orientation)];
    if (!entry.has_value()) {
      entry.emplace(std::invoke(std::forward<Builder>(builder)));
    }
    return *entry;
  }

  template <typename Id>
  [[nodiscard]] const Geometry& at(Id id, eccdb::DesignOrientation orientation) const
  {
    const auto found = _values.find(id.packed());
    if (found == _values.end()) {
      throw std::out_of_range("missing oriented geometry cache entry");
    }
    return found->second[static_cast<size_t>(orientation)].value();
  }

 private:
  entt::dense_map<uint64_t, std::array<std::optional<Geometry>, 8>> _values;
};

struct CachedMasterGeometry
{
  std::vector<LayeredRect> routing;
  std::vector<LayeredRect> cut;
  std::vector<ViaShapes> vias;
  std::vector<LayeredRect> obstacle_routing;
  std::vector<LayeredRect> obstacle_cut;
};

void wrapObstaclesAndMacros(Database& database, const Config& config, const eccdb::DesignStore& design, const eccdb::LibraryStore& library,
                            const eccdb::PhysicalDesignService& physical, const WrapperEntityTables& entities,
                            const EccdbLayerTable& layers, NetSkipCache& skip_cache,
                            OrientedGeometryCache<CachedMasterGeometry>& term_geometry_cache);
void wrapNets(Database& database, const eccdb::DesignStore& design, const eccdb::PhysicalDesignService& physical,
              const WrapperEntityTables& entities, const EccdbLayerTable& layers, NetSkipCache& skip_cache,
              const OrientedGeometryCache<CachedMasterGeometry>& term_geometry_cache);

}  // namespace irt::eccdb_detail

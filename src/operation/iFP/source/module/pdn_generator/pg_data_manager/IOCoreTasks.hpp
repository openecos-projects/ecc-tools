// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "Config.hpp"
#include "Database.hpp"
#include "FPInterface.hpp"
#include "PGGeometry.hpp"

namespace ifp {

enum class DieSide
{
  kLeft,
  kRight,
  kBottom,
  kTop
};

struct IOStripeTarget
{
  PGSegment segment;
  size_t database_index = 0;
};

using IOStripeMap = std::map<std::string, std::vector<IOStripeTarget>>;

struct IOLayerContacts
{
  int32_t direct = 0;
  int32_t bridge = 0;
  int32_t candidates = 0;
  std::set<size_t> stripes;
  std::map<std::string, int32_t> rejected;
  int32_t count() const { return direct + bridge; }
};

struct IOAccessPoint
{
  int32_t tangent = 0;
  int32_t width = 0;
  int32_t separation = 0;
};

struct IOPortTask
{
  Instance* instance = nullptr;
  int32_t port = 0;
  int32_t net_idx = -1;
  DieSide side = DieSide::kBottom;
  IOStripeMap* targets = nullptr;
  std::map<std::string, std::vector<InstancePinShape>> rails;
  std::map<std::string, IOLayerContacts> layers;
  std::map<size_t, int32_t> routes_per_stripe;
  int32_t contacts = 0;
  std::map<std::string, std::vector<IOAccessPoint>> access_points;
  bool outside_core = false;
};

struct IOCoreFailure
{
  std::string terminal;
  std::string reason;
};

inline DieSide getInstanceDieSide(const Database& database, const Instance& instance)
{
  const auto& box = instance.get_bounding_rect();
  const auto& die = database.get_die();
  const int32_t left = std::abs(box.get_ll_x() - die.get_ll_x());
  const int32_t right = std::abs(die.get_ur_x() - box.get_ur_x());
  const int32_t bottom = std::abs(box.get_ll_y() - die.get_ll_y());
  const int32_t top = std::abs(die.get_ur_y() - box.get_ur_y());
  const int32_t min_distance = std::min({left, right, bottom, top});
  if (min_distance == left) return DieSide::kLeft;
  if (min_distance == right) return DieSide::kRight;
  if (min_distance == bottom) return DieSide::kBottom;
  return DieSide::kTop;
}

inline int32_t coreFacingCoordinate(const InstancePinShape& shape, DieSide side)
{
  switch (side) {
    case DieSide::kLeft: return shape.get_ur_x();
    case DieSide::kRight: return -shape.get_ll_x();
    case DieSide::kBottom: return shape.get_ur_y();
    case DieSide::kTop: return -shape.get_ll_y();
  }
  return 0;
}

inline bool pinReachesCoreEdge(const Database& database, const Instance& instance,
                               const std::vector<InstancePinShape>& placed_pins,
                               const std::string& layer_name, DieSide side)
{
  const auto& box = instance.get_bounding_rect();
  const int32_t tolerance = std::max(1, static_cast<int32_t>(3 * database.get_micron_dbu()));
  for (const auto& shape : placed_pins) {
    if (shape.get_layer_name() != layer_name) {
      continue;
    }
    int32_t core_edge = 0;
    int32_t pin_edge = 0;
    switch (side) {
      case DieSide::kLeft:
        core_edge = box.get_ur_x();
        pin_edge = shape.get_ur_x();
        break;
      case DieSide::kRight:
        core_edge = box.get_ll_x();
        pin_edge = shape.get_ll_x();
        break;
      case DieSide::kBottom:
        core_edge = box.get_ur_y();
        pin_edge = shape.get_ur_y();
        break;
      case DieSide::kTop:
        core_edge = box.get_ll_y();
        pin_edge = shape.get_ll_y();
        break;
    }
    if (std::abs(core_edge - pin_edge) <= tolerance) {
      return true;
    }
  }
  return false;
}

inline void collectIOCorePortTasks(
    Database& database,
    const Config& config,
    const std::map<std::pair<std::string, std::string>, int32_t>& bindings,
    std::map<int32_t, IOStripeMap>& stripe_targets,
    PGGeometryIndex& geometry,
    PGGeometryIndex& io_paths,
    std::vector<IOPortTask>& tasks,
    std::vector<IOCoreFailure>& failures)
{
  auto is_io_core_net = [&](const std::string& net_name) {
    return std::find(config.pg_io_core_connect.nets.begin(), config.pg_io_core_connect.nets.end(), net_name)
           != config.pg_io_core_connect.nets.end();
  };
  auto has_routing_layer = [&](const std::string& layer_name) {
    return database.get_routing_layer_name_to_idx_map().contains(layer_name);
  };

  std::map<std::string, std::vector<InstancePinShape>> placed_shapes;
  for (auto& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.is_delete_instance()) {
      continue;
    }
    const auto master_it = database.get_cell_master_map().find(instance.get_master_name());
    if (master_it == database.get_cell_master_map().end()) {
      continue;
    }
    const auto& master = master_it->second;
    const bool io_master = master.get_pad() || master.get_pad_filler() || master.get_corner();
    if (!instance.get_macro() && !io_master) {
      continue;
    }
    auto& shapes = placed_shapes[instance.get_name()];
    shapes = FPI.getPlacedShapes(instance, master.get_pg_pin_shapes());
    for (const auto& shape : shapes) {
      const auto binding = bindings.find({instance.get_name(), shape.get_pin_name()});
      geometry.add(shape.get_layer_name(), shape, binding == bindings.end() ? -1 : binding->second);
    }
    const DieSide side = getInstanceDieSide(database, instance);
    for (const auto& shape : FPI.getPlacedShapes(instance, master.get_obstruction_shapes())) {
      if (io_master && shape.get_layer_name() == "T4M2") {
        io_paths.add(shape.get_layer_name(), shape, -1);
      }
      if (io_master && !shape.get_pin_name().empty()) {
        continue;
      }
      if (io_master && pinReachesCoreEdge(database, instance, shapes, shape.get_layer_name(), side)) {
        continue;
      }
      geometry.add(shape.get_layer_name(), shape, -1);
    }
  }

  auto outermost_rail_outside_core = [&](DieSide side, const std::map<std::string, std::vector<InstancePinShape>>& rails) {
    const auto& core = database.get_core();
    const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
    const int32_t core_low = normal_x ? core.get_ll_y() : core.get_ll_x();
    const int32_t core_high = normal_x ? core.get_ur_y() : core.get_ur_x();
    for (const auto& [layer_name, layer_rails] : rails) {
      if (!has_routing_layer(layer_name)) {
        continue;
      }
      bool layer_reaches_core = false;
      for (const auto& rail : layer_rails) {
        const int32_t rail_low = normal_x ? rail.get_ll_y() : rail.get_ll_x();
        const int32_t rail_high = normal_x ? rail.get_ur_y() : rail.get_ur_x();
        if (std::max(rail_low, core_low) <= std::min(rail_high, core_high)) {
          layer_reaches_core = true;
          break;
        }
      }
      if (!layer_reaches_core) {
        return true;
      }
    }
    return false;
  };

  for (auto& instance : database.get_instance_list()) {
    const std::string& net_name = instance.get_io_cell_net_name();
    if (!instance.get_placed() || instance.is_delete_instance() || net_name.empty() || !is_io_core_net(net_name)) {
      continue;
    }
    const auto net_it = database.get_pg_net_name_to_idx_map().find(net_name);
    if (net_it == database.get_pg_net_name_to_idx_map().end()) {
      continue;
    }
    const int32_t net_idx = net_it->second;
    const auto target_it = stripe_targets.find(net_idx);
    const auto shape_it = placed_shapes.find(instance.get_name());
    const std::string terminal = instance.get_name() + "/" + instance.get_io_cell_pin_name();
    if (target_it == stripe_targets.end() || target_it->second.empty()) {
      failures.push_back({terminal, "NO_SAME_NET_STRIPE"});
      continue;
    }
    if (shape_it == placed_shapes.end()) {
      failures.push_back({terminal, "NO_ROUTING_SHAPE"});
      continue;
    }
    const auto binding = bindings.find({instance.get_name(), instance.get_io_cell_pin_name()});
    if (binding == bindings.end() || binding->second != net_idx) {
      failures.push_back({terminal, "NET_BINDING_MISMATCH"});
      continue;
    }

    std::map<int32_t, std::vector<const InstancePinShape*>> ports;
    for (const auto& shape : shape_it->second) {
      if (shape.get_pin_name() == instance.get_io_cell_pin_name()) {
        ports[shape.get_port_idx()].push_back(&shape);
      }
    }
    bool has_core_port = false;
    for (const auto& [port, port_shapes] : ports) {
      if (std::any_of(port_shapes.begin(), port_shapes.end(), [](const auto* shape) { return shape->is_core_port(); })) {
        has_core_port = true;
        break;
      }
    }
    if (has_core_port) {
      std::set<std::string> core_layers;
      int32_t core_port_idx = -1;
      for (const auto& [port, port_shapes] : ports) {
        const bool core_port = std::any_of(port_shapes.begin(), port_shapes.end(), [](const auto* shape) { return shape->is_core_port(); });
        if (!core_port) continue;
        if (core_port_idx < 0) core_port_idx = port;
        for (const auto* shape : port_shapes) core_layers.insert(shape->get_layer_name());
      }
      for (auto port_it = ports.begin(); port_it != ports.end();) {
        const bool core_port = std::any_of(port_it->second.begin(), port_it->second.end(), [](const auto* shape) { return shape->is_core_port(); });
        if (core_port) {
          ++port_it;
          continue;
        }
        std::vector<const InstancePinShape*> kept;
        for (const auto* shape : port_it->second) {
          if (!core_layers.contains(shape->get_layer_name())) kept.push_back(shape);
        }
        if (!kept.empty() && core_port_idx >= 0) {
          auto& core_shapes = ports[core_port_idx];
          core_shapes.insert(core_shapes.end(), kept.begin(), kept.end());
        }
        port_it = ports.erase(port_it);
      }
    }
    if (ports.empty()) {
      failures.push_back({terminal, "NO_ROUTING_SHAPE"});
      continue;
    }

    const DieSide side = getInstanceDieSide(database, instance);
    const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
    for (const auto& [port, shapes] : ports) {
      std::map<std::string, std::vector<const InstancePinShape*>> layer_shapes;
      for (const auto* shape : shapes) {
        if (!has_routing_layer(shape->get_layer_name())) continue;
        if (!config.pg_io_core_connect.pin_layers.empty()
            && std::find(config.pg_io_core_connect.pin_layers.begin(), config.pg_io_core_connect.pin_layers.end(), shape->get_layer_name())
                   == config.pg_io_core_connect.pin_layers.end()) {
          continue;
        }
        layer_shapes[shape->get_layer_name()].push_back(shape);
      }
      if (layer_shapes.empty()) {
        failures.push_back({terminal + " PORT " + std::to_string(port), "PIN_LAYER_UNAVAILABLE"});
        continue;
      }

      std::map<std::string, std::vector<InstancePinShape>> rails;
      for (auto& [layer, candidates] : layer_shapes) {
        int32_t outer_edge = INT32_MIN;
        for (const auto* shape : candidates) outer_edge = std::max(outer_edge, coreFacingCoordinate(*shape, side));
        auto normal_interval = [&](const InstancePinShape& shape) {
          return normal_x ? std::pair{shape.get_ll_x(), shape.get_ur_x()} : std::pair{shape.get_ll_y(), shape.get_ur_y()};
        };
        auto tangent_low = [&](const InstancePinShape& shape) { return normal_x ? shape.get_ll_y() : shape.get_ll_x(); };
        auto tangent_high = [&](const InstancePinShape& shape) { return normal_x ? shape.get_ur_y() : shape.get_ur_x(); };
        std::sort(candidates.begin(), candidates.end(), [&](const auto* a, const auto* b) {
          return std::pair{normal_interval(*a), tangent_low(*a)} < std::pair{normal_interval(*b), tangent_low(*b)};
        });
        for (const auto* shape : candidates) {
          if (config.pg_io_core_connect.select_outermost_pin && coreFacingCoordinate(*shape, side) != outer_edge) continue;
          auto& merged = rails[layer];
          if (!merged.empty() && normal_interval(merged.back()) == normal_interval(*shape)
              && tangent_low(*shape) <= tangent_high(merged.back())) {
            if (normal_x) merged.back().set_ur_y(std::max(merged.back().get_ur_y(), shape->get_ur_y()));
            else merged.back().set_ur_x(std::max(merged.back().get_ur_x(), shape->get_ur_x()));
          } else {
            merged.push_back(*shape);
          }
        }
        std::stable_sort(rails[layer].begin(), rails[layer].end(), [&](const InstancePinShape& a, const InstancePinShape& b) {
          return (tangent_high(a) - tangent_low(a)) > (tangent_high(b) - tangent_low(b));
        });
      }

      std::set<std::string> required_layers;
      for (const auto& [layer, layer_rails] : rails) {
        if (!layer_rails.empty()) required_layers.insert(layer);
      }
      if (required_layers.empty()) {
        failures.push_back({terminal + " PORT " + std::to_string(port), "PIN_LAYER_UNAVAILABLE"});
        continue;
      }
      if (config.pg_io_core_connect.max_contacts_per_port > 0
          && config.pg_io_core_connect.max_contacts_per_port
                 < (config.pg_io_core_connect.require_each_pin_layer ? static_cast<int32_t>(required_layers.size()) : 1)) {
        failures.push_back({terminal + " PORT " + std::to_string(port), "CONTACT_LIMIT"});
        continue;
      }

      bool outside_core = outermost_rail_outside_core(side, rails);
      for (const auto& task : tasks) {
        if (task.instance == &instance && task.outside_core) {
          outside_core = true;
          break;
        }
      }
      tasks.push_back({&instance, port, net_idx, side, &target_it->second, std::move(rails), {}, {}, 0, {}, outside_core});
      if (outside_core) {
        for (auto& task : tasks) {
          if (task.instance == &instance) task.outside_core = true;
        }
      }
    }
  }
}

}  // namespace ifp

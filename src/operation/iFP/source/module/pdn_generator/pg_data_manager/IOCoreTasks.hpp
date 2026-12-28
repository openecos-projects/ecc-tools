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
  bool optional_filler = false;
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
  if (min_distance == left)
    return DieSide::kLeft;
  if (min_distance == right)
    return DieSide::kRight;
  if (min_distance == bottom)
    return DieSide::kBottom;
  return DieSide::kTop;
}

inline int32_t coreFacingCoordinate(const InstancePinShape& shape, DieSide side)
{
  switch (side) {
    case DieSide::kLeft:
      return shape.get_ur_x();
    case DieSide::kRight:
      return -shape.get_ll_x();
    case DieSide::kBottom:
      return shape.get_ur_y();
    case DieSide::kTop:
      return -shape.get_ll_y();
  }
  return 0;
}

inline std::vector<PlanarRect> subtractRectFromList(const std::vector<PlanarRect>& pieces, const PlanarRect& cutout)
{
  std::vector<PlanarRect> result;
  result.reserve(pieces.size());
  for (const PlanarRect& r : pieces) {
    const int32_t lx = std::max(r.get_ll_x(), cutout.get_ll_x());
    const int32_t ly = std::max(r.get_ll_y(), cutout.get_ll_y());
    const int32_t ux = std::min(r.get_ur_x(), cutout.get_ur_x());
    const int32_t uy = std::min(r.get_ur_y(), cutout.get_ur_y());
    if (lx >= ux || ly >= uy) {
      result.push_back(r);
      continue;
    }
    if (r.get_ll_x() < lx)
      result.emplace_back(r.get_ll_x(), r.get_ll_y(), lx, r.get_ur_y());
    if (ux < r.get_ur_x())
      result.emplace_back(ux, r.get_ll_y(), r.get_ur_x(), r.get_ur_y());
    if (r.get_ll_y() < ly)
      result.emplace_back(lx, r.get_ll_y(), ux, ly);
    if (uy < r.get_ur_y())
      result.emplace_back(lx, uy, ux, r.get_ur_y());
  }
  return result;
}

inline std::map<std::string, std::vector<InstancePinShape>> selectCoreFacingPadShapes(const std::vector<InstancePinShape>& shapes, DieSide side)
{
  const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
  std::map<std::string, std::vector<const InstancePinShape*>> by_layer;
  for (const auto& shape : shapes) {
    by_layer[shape.get_layer_name()].push_back(&shape);
  }
  std::map<std::string, std::vector<InstancePinShape>> result;
  for (auto& [layer, candidates] : by_layer) {
    int32_t outer_edge = INT32_MIN;
    for (const auto* s : candidates) {
      outer_edge = std::max(outer_edge, coreFacingCoordinate(*s, side));
    }
    auto normal_interval = [&](const InstancePinShape& s) {
      return normal_x ? std::pair{s.get_ll_x(), s.get_ur_x()} : std::pair{s.get_ll_y(), s.get_ur_y()};
    };
    auto tangent_low = [&](const InstancePinShape& s) { return normal_x ? s.get_ll_y() : s.get_ll_x(); };
    auto tangent_high = [&](const InstancePinShape& s) { return normal_x ? s.get_ur_y() : s.get_ur_x(); };
    std::sort(candidates.begin(), candidates.end(), [&](const auto* a, const auto* b) {
      return std::pair{normal_interval(*a), tangent_low(*a)} < std::pair{normal_interval(*b), tangent_low(*b)};
    });
    auto& merged = result[layer];
    for (const auto* s : candidates) {
      if (coreFacingCoordinate(*s, side) != outer_edge) {
        continue;
      }
      if (!merged.empty() && normal_interval(merged.back()) == normal_interval(*s) && tangent_low(*s) <= tangent_high(merged.back())) {
        if (normal_x) {
          merged.back().set_ur_y(std::max(merged.back().get_ur_y(), s->get_ur_y()));
        } else {
          merged.back().set_ur_x(std::max(merged.back().get_ur_x(), s->get_ur_x()));
        }
      } else {
        merged.push_back(*s);
      }
    }
  }
  return result;
}

inline std::vector<PlanarRect> subtractPinsFromObstruction(const PlanarRect& obs, const std::vector<PlanarRect>& pins)
{
  std::vector<PlanarRect> pieces{obs};
  for (const auto& pin : pins) {
    pieces = subtractRectFromList(pieces, pin);
    if (pieces.empty()) {
      break;
    }
  }
  return pieces;
}

inline void collectIOCorePortTasks(Database& database, const Config& config, const PGPinBindings& bindings, std::map<int32_t, IOStripeMap>& stripe_targets,
                                   PGGeometryIndex& geometry, PGCutGeometryIndex& cut_geometry, bool technology_rules, std::vector<IOPortTask>& tasks,
                                   std::vector<IOCoreFailure>& failures, const std::map<int32_t, IOStripeMap>* ring_targets = nullptr,
                                   const std::set<std::string>* replaced_special_nets = nullptr)
{
  indexPlacedInstanceCutGeometry(cut_geometry, database, replaced_special_nets);
  for (auto& segment : database.get_pg_segment_list())
    addPGSegmentCutGeometry(cut_geometry, database, segment, technology_rules);

  auto is_io_core_net = [&](const std::string& net_name) {
    return std::find(config.pg_io_core_connect.nets.begin(), config.pg_io_core_connect.nets.end(), net_name) != config.pg_io_core_connect.nets.end();
  };
  auto has_routing_layer = [&](const std::string& layer_name) { return database.get_routing_layer_name_to_idx_map().contains(layer_name); };
  const int32_t configured_bridge_spacing
      = config.pg_io_core_connect.bridge_min_spacing_micron > 0.0
            ? static_cast<int32_t>(std::ceil(config.pg_io_core_connect.bridge_min_spacing_micron * static_cast<double>(database.get_micron_dbu())))
            : 0;
  auto layer_lateral_clear = [&](const std::string& layer_name) {
    auto it = database.get_routing_layer_name_to_idx_map().find(layer_name);
    if (it == database.get_routing_layer_name_to_idx_map().end()) {
      return configured_bridge_spacing;
    }
    const RoutingLayer& layer = database.get_routing_layer_list()[it->second];
    return std::max({0, layer.get_spacing(), layer.get_io_spacing(), configured_bridge_spacing});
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
    std::map<std::string, std::vector<const InstancePinShape*>> pins_by_layer;
    for (const auto& shape : shapes) {
      const auto binding = bindings.find({instance.get_name(), shape.get_pin_name()});
      geometry.add(shape.get_layer_name(), shape, binding == bindings.end() ? -1 : binding->second);
      pins_by_layer[shape.get_layer_name()].push_back(&shape);
    }
    if (instance.get_macro()) {
      for (const auto& shape : instance.get_pin_shape_list()) {
        geometry.add(shape.get_layer_name(), shape, pinNet(bindings, instance, shape));
      }
    }
    const DieSide side = getInstanceDieSide(database, instance);
    const PlanarRect& cell_box = instance.get_bounding_rect();
    for (const auto& shape : FPI.getPlacedShapes(instance, master.get_obstruction_shapes())) {
      if (!shape.get_pin_name().empty()) {
        geometry.add(shape.get_layer_name(), shape, pinNet(bindings, instance, shape));
        continue;
      }
      if (!io_master) {
        if (shape.get_obs_spacing() > 0) {
          geometry.addSpaced(shape.get_layer_name(), shape, -1, -1, shape.get_obs_spacing());
        } else {
          geometry.add(shape.get_layer_name(), shape, -1);
        }
        continue;
      }
      std::vector<PlanarRect> obs_pieces{PlanarRect(shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y())};
      auto pin_it = pins_by_layer.find(shape.get_layer_name());
      if (pin_it != pins_by_layer.end()) {
        const int32_t lateral = layer_lateral_clear(shape.get_layer_name());
        for (const InstancePinShape* pin : pin_it->second) {
          const bool overlaps_pin = shape.get_ll_x() < pin->get_ur_x() && pin->get_ll_x() < shape.get_ur_x() && shape.get_ll_y() < pin->get_ur_y()
                                    && pin->get_ll_y() < shape.get_ur_y();
          const int32_t pad_lateral = overlaps_pin ? lateral : 0;
          // Carve the pin itself and any cell-internal OBS strictly shielded
          // behind it, while preserving all OBS in front of recessed pins and
          // unpinned lateral flanks on every PDK routing layer.
          PlanarRect cutout = *pin;
          if (side == DieSide::kLeft) {
            cutout.set_rect(std::min(cell_box.get_ll_x(), shape.get_ll_x()), pin->get_ll_y() - pad_lateral, pin->get_ur_x(), pin->get_ur_y() + pad_lateral);
          } else if (side == DieSide::kRight) {
            cutout.set_rect(pin->get_ll_x(), pin->get_ll_y() - pad_lateral, std::max(cell_box.get_ur_x(), shape.get_ur_x()), pin->get_ur_y() + pad_lateral);
          } else if (side == DieSide::kBottom) {
            cutout.set_rect(pin->get_ll_x() - pad_lateral, std::min(cell_box.get_ll_y(), shape.get_ll_y()), pin->get_ur_x() + pad_lateral, pin->get_ur_y());
          } else {
            cutout.set_rect(pin->get_ll_x() - pad_lateral, pin->get_ll_y(), pin->get_ur_x() + pad_lateral, std::max(cell_box.get_ur_y(), shape.get_ur_y()));
          }
          obs_pieces = subtractRectFromList(obs_pieces, cutout);
          if (obs_pieces.empty()) {
            break;
          }
        }
      }
      for (const PlanarRect& piece : obs_pieces) {
        if (shape.get_obs_spacing() > 0) {
          geometry.addSpaced(shape.get_layer_name(), piece, -1, -1, shape.get_obs_spacing());
        } else {
          geometry.add(shape.get_layer_name(), piece, -1);
        }
      }
    }
  }

  auto outermost_rail_outside_core = [&](DieSide side, const std::map<std::string, std::vector<InstancePinShape>>& rails, const IOStripeMap* net_rings) {
    const auto& core = database.get_core();
    const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
    int32_t reach_low = normal_x ? core.get_ll_y() : core.get_ll_x();
    int32_t reach_high = normal_x ? core.get_ur_y() : core.get_ur_x();
    const bool has_ring_target = net_rings != nullptr && !net_rings->empty();
    if (has_ring_target) {
      for (const auto& [layer_name, layer_targets] : *net_rings) {
        for (const auto& t : layer_targets) {
          const bool parallel = normal_x ? t.segment.is_vertical() : t.segment.is_horizontal();
          if (!parallel) {
            continue;
          }
          const PlanarRect box = wireRect(t.segment);
          reach_low = std::min(reach_low, normal_x ? box.get_ll_y() : box.get_ll_x());
          reach_high = std::max(reach_high, normal_x ? box.get_ur_y() : box.get_ur_x());
        }
      }
    }
    bool any_layer_reaches = false;
    bool has_valid_layer = false;
    for (const auto& [layer_name, layer_rails] : rails) {
      if (!has_routing_layer(layer_name)) {
        continue;
      }
      has_valid_layer = true;
      bool layer_reaches_core = false;
      for (const auto& rail : layer_rails) {
        const int32_t rail_low = normal_x ? rail.get_ll_y() : rail.get_ll_x();
        const int32_t rail_high = normal_x ? rail.get_ur_y() : rail.get_ur_x();
        if (std::max(rail_low, reach_low) <= std::min(rail_high, reach_high)) {
          layer_reaches_core = true;
          break;
        }
      }
      any_layer_reaches |= layer_reaches_core;
      if ((!has_ring_target || config.pg_io_core_connect.require_each_pin_layer) && !layer_reaches_core) {
        return true;
      }
    }
    if (has_ring_target && !config.pg_io_core_connect.require_each_pin_layer) {
      return has_valid_layer && !any_layer_reaches;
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
    const IOStripeMap* net_rings = nullptr;
    if (ring_targets != nullptr) {
      const auto ring_it = ring_targets->find(net_idx);
      if (ring_it != ring_targets->end() && !ring_it->second.empty()) {
        net_rings = &ring_it->second;
      }
    }
    const bool optional_filler = !instance.is_from_netlist() && instance.get_name().starts_with("IO_FILL_");
    const auto shape_it = placed_shapes.find(instance.get_name());
    const std::string terminal = instance.get_name() + "/" + instance.get_io_cell_pin_name();
    if ((target_it == stripe_targets.end() || target_it->second.empty()) && net_rings == nullptr) {
      if (!optional_filler) {
        failures.push_back({terminal, "NO_SAME_NET_STRIPE"});
      }
      continue;
    }
    if (shape_it == placed_shapes.end()) {
      if (!optional_filler) {
        failures.push_back({terminal, "NO_ROUTING_SHAPE"});
      }
      continue;
    }
    const auto binding = bindings.find({instance.get_name(), instance.get_io_cell_pin_name()});
    if (binding == bindings.end() || binding->second != net_idx) {
      if (!optional_filler) {
        failures.push_back({terminal, "NET_BINDING_MISMATCH"});
      }
      continue;
    }

    std::map<int32_t, std::vector<const InstancePinShape*>> ports;
    for (const auto& shape : shape_it->second) {
      if (shape.get_pin_name() == instance.get_io_cell_pin_name()) {
        ports[shape.get_port_idx()].push_back(&shape);
      }
    }
    const bool has_core_port = std::any_of(ports.begin(), ports.end(), [](const auto& entry) {
      return std::any_of(entry.second.begin(), entry.second.end(), [](const auto* shape) { return shape->is_core_port(); });
    });
    if (has_core_port) {
      std::erase_if(ports, [](auto& entry) {
        std::erase_if(entry.second, [](const auto* shape) { return !shape->is_core_port(); });
        return entry.second.empty();
      });
    }
    if (ports.empty()) {
      if (!optional_filler) {
        failures.push_back({terminal, "NO_ROUTING_SHAPE"});
      }
      continue;
    }

    const DieSide side = getInstanceDieSide(database, instance);
    const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
    for (const auto& [port, shapes] : ports) {
      std::map<std::string, std::vector<const InstancePinShape*>> layer_shapes;
      for (const auto* shape : shapes) {
        if (!has_routing_layer(shape->get_layer_name()))
          continue;
        if (!config.pg_io_core_connect.pin_layers.empty()
            && std::find(config.pg_io_core_connect.pin_layers.begin(), config.pg_io_core_connect.pin_layers.end(), shape->get_layer_name())
                   == config.pg_io_core_connect.pin_layers.end()) {
          continue;
        }
        layer_shapes[shape->get_layer_name()].push_back(shape);
      }
      if (layer_shapes.empty()) {
        if (!optional_filler) {
          failures.push_back({terminal + " PORT " + std::to_string(port), "PIN_LAYER_UNAVAILABLE"});
        }
        continue;
      }

      std::map<std::string, std::vector<InstancePinShape>> rails;
      for (auto& [layer, candidates] : layer_shapes) {
        int32_t outer_edge = INT32_MIN;
        for (const auto* shape : candidates)
          outer_edge = std::max(outer_edge, coreFacingCoordinate(*shape, side));
        auto normal_interval = [&](const InstancePinShape& shape) {
          return normal_x ? std::pair{shape.get_ll_x(), shape.get_ur_x()} : std::pair{shape.get_ll_y(), shape.get_ur_y()};
        };
        auto tangent_low = [&](const InstancePinShape& shape) { return normal_x ? shape.get_ll_y() : shape.get_ll_x(); };
        auto tangent_high = [&](const InstancePinShape& shape) { return normal_x ? shape.get_ur_y() : shape.get_ur_x(); };
        std::sort(candidates.begin(), candidates.end(), [&](const auto* a, const auto* b) {
          return std::pair{normal_interval(*a), tangent_low(*a)} < std::pair{normal_interval(*b), tangent_low(*b)};
        });
        for (const auto* shape : candidates) {
          if (config.pg_io_core_connect.select_outermost_pin && coreFacingCoordinate(*shape, side) != outer_edge)
            continue;
          auto& merged = rails[layer];
          if (!merged.empty() && normal_interval(merged.back()) == normal_interval(*shape) && tangent_low(*shape) <= tangent_high(merged.back())) {
            if (normal_x)
              merged.back().set_ur_y(std::max(merged.back().get_ur_y(), shape->get_ur_y()));
            else
              merged.back().set_ur_x(std::max(merged.back().get_ur_x(), shape->get_ur_x()));
          } else {
            merged.push_back(*shape);
          }
        }
        auto min_span = [](const InstancePinShape& shape) { return std::min(shape.get_width(), shape.get_height()); };
        std::stable_sort(rails[layer].begin(), rails[layer].end(), [&](const InstancePinShape& a, const InstancePinShape& b) {
          const int32_t span_a = tangent_high(a) - tangent_low(a);
          const int32_t span_b = tangent_high(b) - tangent_low(b);
          return span_a != span_b ? span_a > span_b : min_span(a) > min_span(b);
        });
        std::vector<InstancePinShape> deduped;
        deduped.reserve(rails[layer].size());
        for (const auto& candidate_rail : rails[layer]) {
          const bool subsumed = std::any_of(deduped.begin(), deduped.end(), [&](const InstancePinShape& kept) {
            return coreFacingCoordinate(kept, side) == coreFacingCoordinate(candidate_rail, side) && tangent_low(kept) <= tangent_low(candidate_rail)
                   && tangent_high(candidate_rail) <= tangent_high(kept) && min_span(kept) >= min_span(candidate_rail);
          });
          if (!subsumed) {
            deduped.push_back(candidate_rail);
          }
        }
        rails[layer] = std::move(deduped);
      }

      std::set<std::string> required_layers;
      for (const auto& [layer, layer_rails] : rails) {
        if (!layer_rails.empty())
          required_layers.insert(layer);
      }
      if (required_layers.empty()) {
        if (!optional_filler) {
          failures.push_back({terminal + " PORT " + std::to_string(port), "PIN_LAYER_UNAVAILABLE"});
        }
        continue;
      }
      if (config.pg_io_core_connect.max_contacts_per_port > 0
          && config.pg_io_core_connect.max_contacts_per_port
                 < (config.pg_io_core_connect.require_each_pin_layer ? static_cast<int32_t>(required_layers.size()) : 1)) {
        if (!optional_filler) {
          failures.push_back({terminal + " PORT " + std::to_string(port), "CONTACT_LIMIT"});
        }
        continue;
      }

      const bool outside_core = outermost_rail_outside_core(side, rails, net_rings);
      IOStripeMap* stripe_map = (target_it == stripe_targets.end() || target_it->second.empty()) ? nullptr : &target_it->second;
      tasks.push_back({&instance, port, net_idx, side, stripe_map, std::move(rails), {}, {}, 0, {}, outside_core, optional_filler});
    }
  }
  std::stable_partition(tasks.begin(), tasks.end(), [](const IOPortTask& t) { return !t.optional_filler; });
}

struct IOCoreRouteStats
{
  int32_t direct_connections = 0;
  int32_t bridge_connections = 0;
  int32_t cross_layer_connections = 0;
  int32_t pin_cross_section_failures = 0;
  int32_t stripe_cross_section_failures = 0;
  int32_t io_inner_boundary_failures = 0;
  int32_t stripe_inner_boundary_failures = 0;
};

struct IORingPortSummary
{
  std::string terminal;
  std::string ring_name;
  std::string target_layer;
  std::string pin_layer;
  std::string route_layer;
  std::string strategy;
  int32_t finger_count = 0;
  int32_t finger_width = 0;
  int32_t total_access_width = 0;
  int32_t min_finger_spacing = 0;
  int32_t step_via_cuts = 0;
  int32_t target_via_cuts = 0;
  std::string fallback_reason;
};

void reportIOCoreConnect(const Config& config, std::vector<IOPortTask>& tasks, std::vector<IOCoreFailure>& failures, const IOCoreRouteStats& stats,
                         const std::vector<std::string>& contact_details, const std::vector<IORingPortSummary>& ring_summaries = {});

}  // namespace ifp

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
#include "PDNGenerator.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <numeric>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "IOCoreTasks.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

void PDNGenerator::buildIOCoreConnect(PGModel& pg_model)
{
  Monitor monitor;
  auto& database = FPDM.getDatabase();
  auto& config = FPDM.getConfig();
  if (!config.pg_io_core_connect.enabled || database.get_pg_segment_list().empty()) {
    return;
  }

  FPLOG.info(Loc::current(), "Starting dedicated IO core PG connection...");
  FPI.adjustPGLineSegmentListByViaEnclosure();
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  const int32_t configured_bridge_spacing = config.pg_io_core_connect.bridge_min_spacing_micron > 0.0
                                                ? static_cast<int32_t>(std::ceil(
                                                      config.pg_io_core_connect.bridge_min_spacing_micron
                                                      * static_cast<double>(database.get_micron_dbu())))
                                                : 0;
  const int32_t bin_size = std::max(1, 64 * database.get_micron_dbu());
  PGGeometryIndex geometry(bin_size);
  PGGeometryIndex io_paths(bin_size);
  PGGeometryIndex existing_vias(bin_size);
  std::map<std::pair<std::string, std::string>, int32_t> bindings;
  for (size_t net_idx = 0; net_idx < database.get_pg_net_list().size(); ++net_idx) {
    for (const auto& terminal : database.get_pg_net_list()[net_idx].get_instance_pins()) {
      bindings[terminal] = static_cast<int32_t>(net_idx);
    }
  }

  auto is_io_core_net = [&](const std::string& net_name) {
    return std::find(config.pg_io_core_connect.nets.begin(), config.pg_io_core_connect.nets.end(), net_name)
           != config.pg_io_core_connect.nets.end();
  };
  auto snap = [&](int32_t value) { return FPUTIL.alignDown(value, grid); };
  auto via_layer_shapes = [](PGSegment& via_seg) {
    auto shapes = FPI.getPGViaShapes(via_seg);
    if (shapes.empty() && via_seg.get_via_width() > 0 && via_seg.get_via_height() > 0
        && FPI.getPGViaMinSize(via_seg.get_bottom_layer_name(), via_seg.get_top_layer_name()) == std::make_pair(0, 0)) {
      for (const std::string& lname : {via_seg.get_bottom_layer_name(), via_seg.get_top_layer_name()}) {
        InstancePinShape shape;
        shape.set_layer_name(lname);
        shape.set_rect(via_seg.get_start_x() - via_seg.get_via_width() / 2, via_seg.get_start_y() - via_seg.get_via_height() / 2,
                       via_seg.get_start_x() + via_seg.get_via_width() / 2, via_seg.get_start_y() + via_seg.get_via_height() / 2);
        shapes.push_back(shape);
      }
    }
    return shapes;
  };
  auto add_segment_geometry = [&](PGSegment& segment) { addPGSegmentGeometry(geometry, database, segment); };
  for (auto& segment : database.get_pg_segment_list()) {
    add_segment_geometry(segment);
    if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : via_layer_shapes(segment)) existing_vias.add(shape.get_layer_name(), shape, -1);
    }
  }

  const std::vector<bool> supplied = getSupplyReachability(pg_model);
  std::map<int32_t, IOStripeMap> stripe_targets;
  for (size_t index = 0; index < database.get_pg_segment_list().size(); ++index) {
    const auto& segment = database.get_pg_segment_list()[index];
    if (segment.get_type() != PGSegmentType::kStripe || !supplied[index] || !is_io_core_net(segment.get_net_name())) {
      continue;
    }
    const auto net_it = database.get_pg_net_name_to_idx_map().find(segment.get_net_name());
    if (net_it != database.get_pg_net_name_to_idx_map().end()) {
      stripe_targets[net_it->second][segment.get_layer_name()].push_back({segment, index});
    }
  }

  std::vector<IOPortTask> tasks;
  std::vector<IOCoreFailure> failures;
  collectIOCorePortTasks(database, config, bindings, stripe_targets, geometry, io_paths, tasks, failures);

  const bool has_idb_via_rules = std::any_of(config.pg_layer_pair_list.begin(), config.pg_layer_pair_list.end(), [](const PGLayerPair& pair) {
    const auto [w, h] = FPI.getPGViaMinSize(pair.get_first_layer_name(), pair.get_second_layer_name());
    return w > 0 && h > 0;
  });
  auto can_connect_layers = [&](const RoutingLayer& first, const RoutingLayer& second) {
    if (first.get_name() == second.get_name()) return true;
    const std::string& bottom = first.get_order() < second.get_order() ? first.get_name() : second.get_name();
    const std::string& top = first.get_order() < second.get_order() ? second.get_name() : first.get_name();
    const auto [min_w, min_h] = FPI.getPGViaMinSize(bottom, top);
    if (min_w > 0 && min_h > 0) return true;
    if (has_idb_via_rules) return false;
    if (isLayerPairConfigured(bottom, top)) return true;
    const int32_t low_order = std::min(first.get_order(), second.get_order());
    const int32_t high_order = std::max(first.get_order(), second.get_order());
    return std::any_of(config.pg_layer_pair_list.begin(), config.pg_layer_pair_list.end(), [&](const PGLayerPair& pair) {
      auto* a = findRoutingLayer(pair.get_first_layer_name());
      auto* b = findRoutingLayer(pair.get_second_layer_name());
      return a && b && std::min(a->get_order(), b->get_order()) <= low_order && high_order <= std::max(a->get_order(), b->get_order());
    });
  };
  auto pin_width = [&](const InstancePinShape& pin, const RoutingLayer* layer, int32_t target_width) {
    const int32_t span = std::min(pin.get_width(), pin.get_height());
    return (target_width <= span && target_width >= layer->get_min_width()) ? target_width : 0;
  };
  auto make_line = [&](const std::string& net, const std::string& layer, int32_t width, const PlanarCoord& start,
                       const PlanarCoord& end) {
    PGSegment line;
    line.set_net_name(net);
    line.set_layer_name(layer);
    line.set_type(PGSegmentType::kIoWire);
    line.set_width(width);
    line.set_start_coord(start.get_x(), start.get_y());
    line.set_end_coord(end.get_x(), end.get_y());
    line.set_generated(true);
    return line;
  };
  auto positive_overlap = [](const PlanarRect& first, const PlanarRect& second) {
    return first.get_ll_x() < second.get_ur_x() && second.get_ll_x() < first.get_ur_x()
           && first.get_ll_y() < second.get_ur_y() && second.get_ll_y() < first.get_ur_y();
  };
  auto covers_pin_cross_section = [&](const PlanarRect& wire, const InstancePinShape& pin, DieSide side) {
    if (!positive_overlap(wire, pin)) return false;
    if (side == DieSide::kLeft) return wire.get_ur_x() >= pin.get_ur_x() && wire.get_ll_x() < pin.get_ur_x();
    if (side == DieSide::kRight) return wire.get_ll_x() <= pin.get_ll_x() && wire.get_ur_x() > pin.get_ll_x();
    if (side == DieSide::kBottom) return wire.get_ur_y() >= pin.get_ur_y() && wire.get_ll_y() < pin.get_ur_y();
    return wire.get_ll_y() <= pin.get_ll_y() && wire.get_ur_y() > pin.get_ll_y();
  };
  auto contact_box = [](const PGSegment& segment) {
    const int32_t hw = segment.get_width() / 2;
    return PlanarRect(std::min(segment.get_start_x(), segment.get_end_x()) - hw, std::min(segment.get_start_y(), segment.get_end_y()) - hw,
                      std::max(segment.get_start_x(), segment.get_end_x()) + hw, std::max(segment.get_start_y(), segment.get_end_y()) + hw);
  };
  auto covers_stripe_cross_section = [&](const PlanarRect& wire, const PGSegment& stripe) {
    const auto stripe_box = segmentRect(stripe);
    if (!positive_overlap(wire, stripe_box)) return false;
    if (stripe.is_horizontal()) return wire.get_ll_y() <= stripe_box.get_ll_y() && wire.get_ur_y() >= stripe_box.get_ur_y();
    if (stripe.is_vertical()) return wire.get_ll_x() <= stripe_box.get_ll_x() && wire.get_ur_x() >= stripe_box.get_ur_x();
    return false;
  };

  std::vector<std::string> contact_details;
  int32_t connected_ports = 0, direct_connections = 0, bridge_connections = 0, cross_layer_connections = 0;
  int32_t pin_cross_section_failures = 0, stripe_cross_section_failures = 0;
  int32_t io_inner_boundary_failures = 0, stripe_inner_boundary_failures = 0, non_straight_failures = 0;

  enum class RouteMode { kDirectExtension, kCrossLayerBridge, kStraightBridge };
  const auto route_name = [](RouteMode mode) {
    if (mode == RouteMode::kDirectExtension) return "direct_extension";
    return mode == RouteMode::kCrossLayerBridge ? "cross_layer_bridge" : "straight_bridge";
  };

  auto snap_tangent_inside = [&](int32_t value, int32_t low, int32_t high, int32_t width) {
    const int32_t min_center = low + width / 2;
    const int32_t max_center = high - width / 2;
    if (min_center > max_center) return INT32_MIN;
    int32_t result = snap(value);
    if (result < min_center) result = FPUTIL.alignUp(min_center, grid);
    if (result > max_center) result = FPUTIL.alignDown(max_center, grid);
    return result >= min_center && result <= max_center ? result : INT32_MIN;
  };
  auto start_at = [&](DieSide side, const InstancePinShape& pin, int32_t width, int32_t tangent) {
    const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
    const int32_t tangent_coord = normal_x ? snap_tangent_inside(tangent, pin.get_ll_y(), pin.get_ur_y(), width)
                                           : snap_tangent_inside(tangent, pin.get_ll_x(), pin.get_ur_x(), width);
    if (tangent_coord == INT32_MIN) return PlanarCoord(INT32_MIN, INT32_MIN);
    if (side == DieSide::kLeft) return PlanarCoord(pin.get_ur_x() - width, tangent_coord);
    if (side == DieSide::kRight) return PlanarCoord(pin.get_ll_x() + width, tangent_coord);
    if (side == DieSide::kBottom) return PlanarCoord(tangent_coord, pin.get_ur_y() - width);
    return PlanarCoord(tangent_coord, pin.get_ll_y() + width);
  };
  auto inner_boundary_point = [](DieSide side, const PlanarRect& box, int32_t tangent) {
    if (side == DieSide::kLeft) return PlanarCoord(box.get_ur_x(), tangent);
    if (side == DieSide::kRight) return PlanarCoord(box.get_ll_x(), tangent);
    if (side == DieSide::kBottom) return PlanarCoord(tangent, box.get_ur_y());
    return PlanarCoord(tangent, box.get_ll_y());
  };
  auto direct_extension_target_point = [](DieSide side, const PGSegment& target, const PlanarCoord& start) {
    const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
    if (target.is_horizontal() && normal_x) {
      return PlanarCoord(side == DieSide::kLeft ? target.get_start_x() : target.get_end_x(), start.get_y());
    }
    if (target.is_vertical() && !normal_x) {
      return PlanarCoord(start.get_x(), side == DieSide::kBottom ? target.get_start_y() : target.get_end_y());
    }
    return PlanarCoord(INT32_MIN, INT32_MIN);
  };
  auto bridge_target_inner_boundary = [](DieSide side, const PGSegment& target, const PlanarCoord& start) {
    if (target.is_horizontal()) {
      const int32_t x_low = target.get_ll_x() + target.get_width() / 2;
      const int32_t x_high = target.get_ur_x() - target.get_width() / 2;
      if (start.get_x() < x_low || start.get_x() > x_high) return PlanarCoord(INT32_MIN, INT32_MIN);
      return side == DieSide::kBottom ? PlanarCoord(start.get_x(), target.get_ur_y()) : PlanarCoord(start.get_x(), target.get_ll_y());
    }
    if (target.is_vertical()) {
      const int32_t y_low = target.get_ll_y() + target.get_width() / 2;
      const int32_t y_high = target.get_ur_y() - target.get_width() / 2;
      if (start.get_y() < y_low || start.get_y() > y_high) return PlanarCoord(INT32_MIN, INT32_MIN);
      return side == DieSide::kLeft ? PlanarCoord(target.get_ur_x(), start.get_y()) : PlanarCoord(target.get_ll_x(), start.get_y());
    }
    return PlanarCoord(INT32_MIN, INT32_MIN);
  };
  auto cross_layer_target_outer_boundary = [&](DieSide side, const PGSegment& target, const PlanarCoord& start, int32_t width) {
    const PlanarRect target_box = wireRect(target);
    if (target.is_vertical() && (side == DieSide::kLeft || side == DieSide::kRight)) {
      if (start.get_y() - width / 2 < target_box.get_ll_y() || start.get_y() + width / 2 > target_box.get_ur_y()) {
        return PlanarCoord(INT32_MIN, INT32_MIN);
      }
      const int32_t end_x = side == DieSide::kLeft ? FPUTIL.alignUp(target_box.get_ur_x(), grid)
                                                   : FPUTIL.alignDown(target_box.get_ll_x(), grid);
      return PlanarCoord(end_x, start.get_y());
    }
    if (target.is_horizontal() && (side == DieSide::kBottom || side == DieSide::kTop)) {
      if (start.get_x() - width / 2 < target_box.get_ll_x() || start.get_x() + width / 2 > target_box.get_ur_x()) {
        return PlanarCoord(INT32_MIN, INT32_MIN);
      }
      const int32_t end_y = side == DieSide::kBottom ? FPUTIL.alignUp(target_box.get_ur_y(), grid)
                                                     : FPUTIL.alignDown(target_box.get_ll_y(), grid);
      return PlanarCoord(start.get_x(), end_y);
    }
    return PlanarCoord(INT32_MIN, INT32_MIN);
  };
  auto access_separation = [&](const RoutingLayer& layer, int32_t width, const PlanarCoord& start, const PlanarCoord& end) {
    int32_t separation = std::max(grid, layer.get_io_spacing());
    const int32_t gap = (std::abs(end.get_x() - start.get_x()) + std::abs(end.get_y() - start.get_y())) - width;
    if (gap > 0 && layer.get_min_enclosed_area() > 0) {
      separation = std::max(separation, static_cast<int32_t>((int64_t(layer.get_min_enclosed_area()) + gap - 1) / gap));
    }
    return std::max(separation, configured_bridge_spacing);
  };
  auto port_satisfied = [&](const IOPortTask& task) {
    const auto& options = config.pg_io_core_connect;
    if (task.contacts < options.min_contacts_per_port) return false;
    if (options.require_each_pin_layer) {
      for (const auto& [name, shapes] : task.rails) {
        auto it = task.layers.find(name);
        if (it == task.layers.end() || it->second.count() == 0) return false;
      }
    }
    return true;
  };

  for (auto& task : tasks) {
    if (task.outside_core) continue;
    auto& instance = *task.instance;
    const auto& net_name = instance.get_io_cell_net_name();
    const int32_t net_idx = task.net_idx;
    const int32_t port = task.port;
    const DieSide side = task.side;
    const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;

    auto can_add = [&](const std::string& pin_layer_name, size_t stripe_id) {
      const auto& options = config.pg_io_core_connect;
      if (options.max_routes_per_stripe > 0 && task.routes_per_stripe[stripe_id] >= options.max_routes_per_stripe) return false;
      int32_t missing_other_layers = 0;
      for (const auto& [name, shapes] : task.rails) {
        if (name != pin_layer_name && task.layers[name].count() == 0) ++missing_other_layers;
      }
      if (!options.require_each_pin_layer) missing_other_layers = 0;
      if (options.max_contacts_per_port > 0 && task.contacts + missing_other_layers >= options.max_contacts_per_port) return false;
      return options.connect_all_legal_stripes || task.contacts < options.min_contacts_per_port
             || (options.require_each_pin_layer && task.layers[pin_layer_name].count() == 0);
    };

    auto try_straight_path = [&](const InstancePinShape& pin, const IOStripeTarget& target, int32_t width,
                                 const PlanarCoord& start, const PlanarCoord& io_inner, const PlanarCoord& end, RouteMode mode) {
      const std::string& pin_layer_name = pin.get_layer_name();
      const std::string& target_layer_name = target.segment.get_layer_name();
      auto& stats = task.layers[pin_layer_name];
      if (!can_add(pin_layer_name, target.database_index)) return false;
      ++stats.candidates;
      auto reject = [&](const std::string& reason) {
        ++stats.rejected[reason];
        return false;
      };

      auto* route_layer = findRoutingLayer(pin_layer_name);
      auto* target_layer = findRoutingLayer(target_layer_name);
      if (route_layer == nullptr || target_layer == nullptr) return reject("PIN_LAYER_UNAVAILABLE");
      const bool cross_layer = mode == RouteMode::kCrossLayerBridge;
      if (!cross_layer && pin_layer_name != target_layer_name) return reject("SAME_LAYER_REQUIRED");
      if (width < route_layer->get_min_width() || (route_layer->get_max_width() > 0 && width > route_layer->get_max_width())) {
        return reject("ILLEGAL_WIDTH");
      }
      if (!cross_layer && width != target.segment.get_width()) return reject("ILLEGAL_WIDTH");
      if (width % (2 * grid) != 0) return reject("OFF_GRID_WIDTH");
      if (start == end) return reject("ALREADY_TOUCHING");

      const bool horizontal = start.get_y() == end.get_y();
      const bool vertical = start.get_x() == end.get_x();
      if (!horizontal && !vertical) {
        ++non_straight_failures;
        return reject("NON_STRAIGHT_PATH");
      }
      const int32_t first_axis = horizontal ? start.get_x() : start.get_y();
      const int32_t mid_axis = horizontal ? io_inner.get_x() : io_inner.get_y();
      const int32_t last_axis = horizontal ? end.get_x() : end.get_y();
      if ((horizontal && io_inner.get_y() != start.get_y()) || (vertical && io_inner.get_x() != start.get_x())) {
        ++non_straight_failures;
        return reject("NON_STRAIGHT_PATH");
      }
      const bool forward = last_axis > first_axis;
      if (forward ? (mid_axis <= first_axis || last_axis < mid_axis) : (mid_axis >= first_axis || last_axis > mid_axis)) {
        ++io_inner_boundary_failures;
        return reject("IO_INNER_BOUNDARY_NOT_REACHED");
      }
      if (mode == RouteMode::kStraightBridge) {
        const int32_t tangent = normal_x ? start.get_y() : start.get_x();
        if (end != inner_boundary_point(side, segmentRect(target.segment), tangent)) {
          ++stripe_inner_boundary_failures;
          return reject("STRIPE_INNER_BOUNDARY_NOT_REACHED");
        }
      }

      if (start.get_x() % grid || start.get_y() % grid || io_inner.get_x() % grid || io_inner.get_y() % grid
          || end.get_x() % grid || end.get_y() % grid) {
        return reject("OFF_GRID_PATH");
      }
      const int32_t tangent = normal_x ? start.get_y() : start.get_x();
      const int32_t separation = access_separation(*route_layer, width, start, end);
      for (const auto& access : task.access_points[pin_layer_name]) {
        if (std::abs(tangent - access.tangent) < (width + access.width) / 2 + std::max(separation, access.separation)) {
          return reject("ACCESS_SPACING_OR_HOLE_AREA");
        }
      }

      const auto& die = database.get_die();
      auto full_line = make_line(net_name, pin_layer_name, width, start, end);
      const PlanarRect wire_box = wireRect(full_line);
      if (wire_box.get_ll_x() < die.get_ll_x() || wire_box.get_ll_y() < die.get_ll_y()
          || wire_box.get_ur_x() > die.get_ur_x() || wire_box.get_ur_y() > die.get_ur_y()) {
        return reject("OUTSIDE_DIE");
      }
      const int64_t area = int64_t(width) * (std::abs(end.get_x() - start.get_x()) + std::abs(end.get_y() - start.get_y()) + width);
      if (area < route_layer->get_min_area()) return reject("MIN_AREA");
      if (!geometry.clear(pin_layer_name, wire_box, net_idx, separation)) return reject("FOREIGN_METAL_OR_OBS");
      const PlanarRect target_seg_box = segmentRect(target.segment);
      if (!io_paths.clear(pin_layer_name, wire_box, -2, separation, cross_layer ? nullptr : &target_seg_box)) {
        return reject("BRIDGE_BLOCKED_SPACING");
      }
      const int32_t same_net_via_clearance = std::max(
          {separation, route_layer->get_spacing(), target_layer->get_spacing(),
           route_layer->get_prefer_track_pitch(), target_layer->get_prefer_track_pitch()});
      if (cross_layer && !existing_vias.clear(pin_layer_name, wire_box, -2, same_net_via_clearance)) {
        return reject("SAME_NET_VIA_SPACING");
      }

      const PlanarRect pin_contact_box = segmentRect(full_line);
      if (!covers_pin_cross_section(pin_contact_box, pin, side)) {
        ++pin_cross_section_failures;
        return reject("PIN_CROSS_SECTION_NOT_COVERED");
      }
      const PlanarRect stripe_contact_box = cross_layer ? wire_box : contact_box(full_line);
      if (!covers_stripe_cross_section(stripe_contact_box, target.segment)) {
        ++stripe_cross_section_failures;
        return reject("STRIPE_CROSS_SECTION_NOT_COVERED");
      }

      if (cross_layer) {
        const bool pin_lower = route_layer->get_order() < target_layer->get_order();
        const std::string& bottom_layer = pin_lower ? pin_layer_name : target_layer_name;
        const std::string& top_layer = pin_lower ? target_layer_name : pin_layer_name;
        const PlanarRect target_wire_box = wireRect(target.segment);
        const PlanarRect& bottom_rect = pin_lower ? wire_box : target_wire_box;
        const PlanarRect& top_rect = pin_lower ? target_wire_box : wire_box;
        const PlanarRect overlap = getOverlapRect(wire_box, target_wire_box);
        if (overlap.get_width() <= 0 || overlap.get_height() <= 0) return reject("CROSS_LAYER_VIA_INFEASIBLE");

        int32_t via_x = FPUTIL.alignDown((overlap.get_ll_x() + overlap.get_ur_x()) / 2, grid);
        int32_t via_y = FPUTIL.alignDown((overlap.get_ll_y() + overlap.get_ur_y()) / 2, grid);
        int32_t via_w = overlap.get_width();
        int32_t via_h = overlap.get_height();
        const auto [min_w, min_h] = FPI.getPGViaMinSize(bottom_layer, top_layer);
        if (min_w > 0 && min_h > 0) {
          const auto landing = fitLayerCrossingVia(bottom_layer, bottom_rect, top_layer, top_rect, overlap, min_w, min_h, grid);
          if (!landing.has_value()) return reject("CROSS_LAYER_VIA_INFEASIBLE");
          via_x = landing->x;
          via_y = landing->y;
          via_w = landing->width;
          via_h = landing->height;
        }
        PGSegment probe_via;
        probe_via.set_net_name(net_name);
        probe_via.set_type(PGSegmentType::kVia);
        probe_via.set_bottom_layer_name(bottom_layer);
        probe_via.set_top_layer_name(top_layer);
        probe_via.set_start_coord(via_x, via_y);
        probe_via.set_generated(true);
        if (!fitVia(probe_via, via_w, via_h)) return reject("CROSS_LAYER_VIA_INFEASIBLE");
        for (const auto& shape : via_layer_shapes(probe_via)) {
          auto* via_layer = findRoutingLayer(shape.get_layer_name());
          if (via_layer == nullptr) return reject("CROSS_LAYER_VIA_INFEASIBLE");
          const int32_t via_spacing = std::max(0, via_layer->get_spacing());
          const int32_t via_keepout = std::max(via_spacing, same_net_via_clearance);
          if (shape.get_ll_x() < die.get_ll_x() || shape.get_ll_y() < die.get_ll_y()
              || shape.get_ur_x() > die.get_ur_x() || shape.get_ur_y() > die.get_ur_y()
              || !geometry.clear(shape.get_layer_name(), shape, net_idx, via_spacing)
              || !io_paths.clear(shape.get_layer_name(), shape, -2, via_keepout)
              || !existing_vias.clear(shape.get_layer_name(), shape, -2, via_keepout)) {
            return reject("CROSS_LAYER_VIA_BLOCKED");
          }
        }
        const size_t before_via = database.get_pg_segment_list().size();
        if (!addViaSegment(pg_model, net_name, bottom_layer, top_layer, "", via_x, via_y, via_w, via_h)) {
          return reject("CROSS_LAYER_VIA_INFEASIBLE");
        }
        if (database.get_pg_segment_list().size() > before_via) {
          PGSegment& added_via = database.get_pg_segment_list().back();
          for (const auto& shape : via_layer_shapes(added_via)) {
            geometry.add(shape.get_layer_name(), shape, net_idx);
            io_paths.add(shape.get_layer_name(), shape, -1);
            existing_vias.add(shape.get_layer_name(), shape, -1);
          }
        }
      }

      database.get_pg_segment_list().push_back(full_line);
      add_segment_geometry(full_line);
      io_paths.add(full_line.get_layer_name(), wire_box, -1);

      task.access_points[pin_layer_name].push_back({tangent, width, separation});
      ++task.contacts;
      ++task.routes_per_stripe[target.database_index];
      stats.stripes.insert(target.database_index);
      if (mode == RouteMode::kDirectExtension) {
        ++stats.direct;
        ++direct_connections;
      } else {
        ++stats.bridge;
        ++bridge_connections;
        if (cross_layer) ++cross_layer_connections;
      }

      const int32_t pad_x = std::midpoint(start.get_x(), io_inner.get_x());
      const int32_t pad_y = std::midpoint(start.get_y(), io_inner.get_y());
      const auto& box = instance.get_bounding_rect();
      const int64_t center_distance = std::abs(2LL * pad_x - box.get_ll_x() - box.get_ur_x())
                                      + std::abs(2LL * pad_y - box.get_ll_y() - box.get_ur_y());
      const IOPowerLocation candidate{net_name, pin_layer_name, route_layer->get_order(), pad_x, pad_y, center_distance};
      auto [best, inserted] = pg_model.get_io_power_locations().try_emplace(instance.get_name(), candidate);
      if (!inserted && candidate.preferredTo(best->second)) best->second = candidate;

      contact_details.push_back(FPUTIL.getString(
          instance.get_name(), "/", instance.get_io_cell_pin_name(), " PORT ", port, " net=", net_name, " mode=", route_name(mode),
          " pin_layer=", pin_layer_name, " route_layer=", pin_layer_name, " target_layer=", target_layer_name,
          " lateral_layer=NA stripe_id=", target.database_index, " width=", width, " segments=1 spacing=", separation,
          " start=(", start.get_x(), ",", start.get_y(), ") end=(", end.get_x(), ",", end.get_y(), ")",
          " io_inner=(", io_inner.get_x(), ",", io_inner.get_y(), ")",
          " stripe_inner=", mode == RouteMode::kDirectExtension ? std::string("NA") : FPUTIL.getString("(", end.get_x(), ",", end.get_y(), ")"),
          " pin_box=", pin_contact_box.get_ll_x(), ",", pin_contact_box.get_ll_y(), ",", pin_contact_box.get_ur_x(), ",", pin_contact_box.get_ur_y(),
          " stripe_box=", stripe_contact_box.get_ll_x(), ",", stripe_contact_box.get_ll_y(), ",", stripe_contact_box.get_ur_x(), ",", stripe_contact_box.get_ur_y()));
      return true;
    };

    auto normal_gap_to_stripe = [&](const InstancePinShape& pin, const PGSegment& stripe) -> int64_t {
      const PlanarRect stripe_box = wireRect(stripe);
      if (side == DieSide::kLeft) return stripe_box.get_ll_x() >= pin.get_ur_x() ? stripe_box.get_ll_x() - pin.get_ur_x() : INT64_MAX;
      if (side == DieSide::kRight) return pin.get_ll_x() >= stripe_box.get_ur_x() ? pin.get_ll_x() - stripe_box.get_ur_x() : INT64_MAX;
      if (side == DieSide::kBottom) return stripe_box.get_ll_y() >= pin.get_ur_y() ? stripe_box.get_ll_y() - pin.get_ur_y() : INT64_MAX;
      return pin.get_ll_y() >= stripe_box.get_ur_y() ? pin.get_ll_y() - stripe_box.get_ur_y() : INT64_MAX;
    };

    // Pass 1: Same-layer collinear direct extensions (zero vias).
    if (config.pg_io_core_connect.allow_direct_extension) {
      for (const auto& [layer_name, rails] : task.rails) {
        auto found = task.targets->find(layer_name);
        if (found == task.targets->end()) continue;
        auto* layer = findRoutingLayer(layer_name);
        for (const auto& target : found->second) {
          const bool perpendicular = normal_x ? target.segment.is_horizontal() : target.segment.is_vertical();
          if (!perpendicular || !can_add(layer_name, target.database_index)) continue;
          for (const auto& pin : rails) {
            const int32_t width = pin_width(pin, layer, target.segment.get_width());
            if (width == 0) {
              ++task.layers[layer_name].rejected["PIN_NARROWER_THAN_STRIPE"];
              continue;
            }
            const int32_t low = normal_x ? pin.get_ll_y() : pin.get_ll_x();
            const int32_t high = normal_x ? pin.get_ur_y() : pin.get_ur_x();
            const int32_t first = FPUTIL.alignUp(low + width / 2, grid);
            const int32_t last = FPUTIL.alignDown(high - width / 2, grid);
            const int32_t coordinate = normal_x ? target.segment.get_start_y() : target.segment.get_start_x();
            if (coordinate < first || coordinate > last) continue;
            const auto start = start_at(side, pin, width, coordinate);
            if (start.get_x() == INT32_MIN || start.get_y() == INT32_MIN) continue;
            const auto io_inner = inner_boundary_point(side, pin, normal_x ? start.get_y() : start.get_x());
            const auto end = direct_extension_target_point(side, target.segment, start);
            if (end.get_x() == INT32_MIN || end.get_y() == INT32_MIN) continue;
            try_straight_path(pin, target, width, start, io_inner, end, RouteMode::kDirectExtension);
          }
        }
      }
    }

    // Pass 2: Unified straight bridge onto parallel core stripes.
    // OpenROAD PadDirectConnectionStraps-style preferred-direction cross-layer
    // bridges (zero same-layer collision with opposite-net stripes) run ahead of
    // same-layer straight bridges.
    if (config.pg_io_core_connect.allow_bridge && !port_satisfied(task)) {
      struct BridgePair
      {
        int32_t same_layer = 0;
        int32_t non_preferred = 0;
        int32_t order_jump = 0;
        int32_t neg_pin_order = 0;
        std::string pin_layer;
        std::string target_layer;
        bool operator<(const BridgePair& other) const
        {
          return std::tie(same_layer, non_preferred, order_jump, neg_pin_order, pin_layer, target_layer)
                 < std::tie(other.same_layer, other.non_preferred, other.order_jump, other.neg_pin_order, other.pin_layer, other.target_layer);
        }
      };
      std::vector<BridgePair> pairs;
      const Direction desired_dir = normal_x ? Direction::kHorizontal : Direction::kVertical;
      for (const auto& [pin_layer_name, rails] : task.rails) {
        auto* pin_layer = findRoutingLayer(pin_layer_name);
        if (pin_layer == nullptr) continue;
        for (const auto& [target_layer_name, targets] : *task.targets) {
          if (targets.empty()) continue;
          auto* target_layer = findRoutingLayer(target_layer_name);
          if (target_layer == nullptr || !can_connect_layers(*pin_layer, *target_layer)) continue;
          const bool has_parallel = std::any_of(targets.begin(), targets.end(), [&](const IOStripeTarget& t) {
            return normal_x ? t.segment.is_vertical() : t.segment.is_horizontal();
          });
          if (!has_parallel) continue;
          const int32_t same = pin_layer_name == target_layer_name ? 1 : 0;
          const int32_t non_pref = pin_layer->get_prefer_direction() == desired_dir ? 0 : 1;
          if (same == 0 && non_pref != 0) continue;
          pairs.push_back({same, non_pref, std::abs(pin_layer->get_order() - target_layer->get_order()), -pin_layer->get_order(),
                           pin_layer_name, target_layer_name});
        }
      }
      std::sort(pairs.begin(), pairs.end());

      for (const auto& pair : pairs) {
        if (port_satisfied(task) && (!config.pg_io_core_connect.require_each_pin_layer || task.layers[pair.pin_layer].count() > 0)) {
          continue;
        }
        const bool cross_layer = pair.same_layer == 0;
        auto* pin_layer = findRoutingLayer(pair.pin_layer);
        const auto& rails = task.rails.at(pair.pin_layer);
        std::vector<IOStripeTarget> targets;
        for (const auto& t : task.targets->at(pair.target_layer)) {
          if (normal_x ? t.segment.is_vertical() : t.segment.is_horizontal()) targets.push_back(t);
        }

        for (const auto& pin : rails) {
          std::stable_sort(targets.begin(), targets.end(), [&](const IOStripeTarget& a, const IOStripeTarget& b) {
            return normal_gap_to_stripe(pin, a.segment) < normal_gap_to_stripe(pin, b.segment);
          });
          int64_t depth_cap = INT64_MAX;
          if (!cross_layer) {
            for (const auto& candidate : targets) depth_cap = std::min(depth_cap, normal_gap_to_stripe(pin, candidate.segment));
          }
          for (const auto& target : targets) {
            const int64_t gap = normal_gap_to_stripe(pin, target.segment);
            if (gap == INT64_MAX || gap > depth_cap) break;
            if (!can_add(pair.pin_layer, target.database_index)) continue;

            const int32_t max_pin_w = (cross_layer && pin_layer->get_max_width() > 0) ? pin_layer->get_max_width() : target.segment.get_width();
            const int32_t desired_w = cross_layer ? FPUTIL.alignDown(std::min(target.segment.get_width(), max_pin_w), 2 * grid)
                                                  : target.segment.get_width();
            const int32_t width = pin_width(pin, pin_layer, desired_w);
            if (width == 0) {
              ++task.layers[pair.pin_layer].rejected["PIN_NARROWER_THAN_STRIPE"];
              continue;
            }
            const PlanarRect target_box = wireRect(target.segment);
            const int32_t low = cross_layer ? std::max(normal_x ? pin.get_ll_y() : pin.get_ll_x(),
                                                       normal_x ? target_box.get_ll_y() : target_box.get_ll_x())
                                            : (normal_x ? pin.get_ll_y() : pin.get_ll_x());
            const int32_t high = cross_layer ? std::min(normal_x ? pin.get_ur_y() : pin.get_ur_x(),
                                                        normal_x ? target_box.get_ur_y() : target_box.get_ur_x())
                                             : (normal_x ? pin.get_ur_y() : pin.get_ur_x());
            const int32_t first = FPUTIL.alignUp(low + width / 2, grid);
            const int32_t last = FPUTIL.alignDown(high - width / 2, grid);
            if (first > last) continue;

            const int32_t separation = std::max({grid, pin_layer->get_io_spacing(), configured_bridge_spacing});
            const int32_t accept_step = FPUTIL.alignUp(width + separation, grid);
            const int32_t reject_step = cross_layer
                                            ? std::max(grid, FPUTIL.alignUp(std::max(grid, pin_layer->get_spacing()) / 2, grid))
                                            : accept_step;
            bool any_on_target = false;
            for (int64_t tangent = first; tangent <= last;) {
              if (!can_add(pair.pin_layer, target.database_index)) break;
              const auto start = start_at(side, pin, width, static_cast<int32_t>(tangent));
              if (start.get_x() == INT32_MIN || start.get_y() == INT32_MIN) { tangent += reject_step; continue; }
              const auto io_inner = inner_boundary_point(side, pin, normal_x ? start.get_y() : start.get_x());
              const auto end = cross_layer ? cross_layer_target_outer_boundary(side, target.segment, start, width)
                                           : bridge_target_inner_boundary(side, target.segment, start);
              if (end.get_x() == INT32_MIN || end.get_y() == INT32_MIN) {
                if (!cross_layer) ++task.layers[pair.pin_layer].rejected["NO_STRAIGHT_PATH"];
                tangent += reject_step;
                continue;
              }
              const bool ok = try_straight_path(pin, target, width, start, io_inner, end,
                                                cross_layer ? RouteMode::kCrossLayerBridge : RouteMode::kStraightBridge);
              any_on_target |= ok;
              tangent += ok ? accept_step : reject_step;
            }
            if (cross_layer && any_on_target) depth_cap = gap;
          }
        }
      }
    }
  }

  std::vector<std::string> layer_details;
  int32_t ports_with_any_contact = 0;
  for (auto& task : tasks) {
    const std::string terminal = task.instance->get_name() + "/" + task.instance->get_io_cell_pin_name() + " PORT " + std::to_string(task.port);
    bool complete = true;
    for (const auto& [layer, rails] : task.rails) {
      const auto& stats = task.layers[layer];
      if (config.pg_io_core_connect.require_each_pin_layer && stats.count() == 0) {
        failures.push_back({terminal, "NO_LEGAL_PATH_" + layer});
        complete = false;
      }
      std::string detail = FPUTIL.getString(terminal, " policy=straight outside_core_range=", task.outside_core, " layer=", layer,
                                            " rails=", rails.size(), " routes=", stats.count(), " stripes=", stats.stripes.size(),
                                            " direct=", stats.direct, " bridge=", stats.bridge, " bend=0 detour=0 candidates=", stats.candidates);
      for (const auto& [reason, count] : stats.rejected) detail += FPUTIL.getString(" ", reason, "=", count);
      layer_details.push_back(std::move(detail));
    }
    if (task.contacts < config.pg_io_core_connect.min_contacts_per_port) {
      failures.push_back({terminal, "INSUFFICIENT_CONTACTS"});
      complete = false;
    }
    if (task.contacts > 0) ++ports_with_any_contact;
    if (complete) ++connected_ports;
  }
  std::set<std::string> unresolved, outside_core_instances;
  for (const auto& failure : failures) unresolved.insert(failure.terminal);
  for (const auto& task : tasks) if (task.outside_core) outside_core_instances.insert(task.instance->get_name());

  FPLOG.info(Loc::current(), "IO core PG: ", connected_ports, " connected ports, ", unresolved.size(), " unresolved ports, ",
             ports_with_any_contact, " ports with any contact (direct=", direct_connections, ", bridge=", bridge_connections,
             ", cross_layer=", cross_layer_connections, ", out_of_core_cells=", outside_core_instances.size(), ").");
  if (!config.pg_temp_directory_path.empty()) {
    std::ofstream report(config.pg_temp_directory_path + "/io_core_connect.rpt");
    report << "Connected ports: " << connected_ports << "\nUnresolved ports: " << unresolved.size()
           << "\nPorts with any contact: " << ports_with_any_contact << "\nDirect connections: " << direct_connections
           << "\nBridge connections: " << bridge_connections << "\nCross-layer bridge connections: " << cross_layer_connections
           << "\nManhattan connections: 0\nDetour connections: 0\nDetour layer-change connections: 0"
           << "\nManhattan direct-extension connections: 0\nManhattan bridge connections: 0"
           << "\nOut-of-core IO cells: " << outside_core_instances.size() << "\nPin cross-section failures: " << pin_cross_section_failures
           << "\nStripe cross-section failures: " << stripe_cross_section_failures << "\nIO inner-boundary failures: " << io_inner_boundary_failures
           << "\nStripe inner-boundary failures: " << stripe_inner_boundary_failures << "\nDetour endpoint failures: 0"
           << "\nNon-straight path failures: " << non_straight_failures << "\n";
    for (const auto& failure : failures) report << failure.terminal << " " << failure.reason << "\n";
    report << "[layers]\n";
    for (const auto& detail : layer_details) report << detail << "\n";
    report << "[contacts: DBU]\n";
    for (const auto& contact : contact_details) report << contact << "\n";
  }
  if (!failures.empty()) {
    if (config.pg_io_core_connect.fail_on_unresolved) FPLOG.error(Loc::current(), "IO core PG incomplete: ", unresolved.size(), " ports. See io_core_connect.rpt.");
    else FPLOG.warn(Loc::current(), "IO core PG incomplete: ", unresolved.size(), " ports; continuing. See io_core_connect.rpt.");
  }
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

}  // namespace ifp

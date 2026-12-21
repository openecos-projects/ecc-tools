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
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

inline int32_t pinRouteWidth(const InstancePinShape& pin, DieSide side, const RoutingLayer* layer, int32_t target_width)
{
  if (layer == nullptr || target_width < layer->get_min_width() || (layer->get_max_width() > 0 && target_width > layer->get_max_width())) {
    return 0;
  }
  const int32_t span = (side == DieSide::kLeft || side == DieSide::kRight) ? pin.get_height() : pin.get_width();
  return target_width <= span ? target_width : 0;
}

inline PGSegment makeIOLine(const std::string& net, const std::string& layer, int32_t width, const PlanarCoord& start, const PlanarCoord& end)
{
  PGSegment line;
  line.set_net_name(net);
  line.set_layer_name(layer);
  line.set_type(PGSegmentType::kIoWire);
  line.set_width(width);
  line.set_start_coord(start.get_x(), start.get_y());
  line.set_end_coord(end.get_x(), end.get_y());
  line.set_generated(true);
  return line;
}

inline bool positiveOverlap(const PlanarRect& first, const PlanarRect& second)
{
  return first.get_ll_x() < second.get_ur_x() && second.get_ll_x() < first.get_ur_x() && first.get_ll_y() < second.get_ur_y()
         && second.get_ll_y() < first.get_ur_y();
}

inline bool coversPinCrossSection(const PlanarRect& wire, const InstancePinShape& pin, DieSide side)
{
  if (!positiveOverlap(wire, pin))
    return false;
  if (side == DieSide::kLeft)
    return wire.get_ur_x() >= pin.get_ur_x() && wire.get_ll_x() < pin.get_ur_x();
  if (side == DieSide::kRight)
    return wire.get_ll_x() <= pin.get_ll_x() && wire.get_ur_x() > pin.get_ll_x();
  if (side == DieSide::kBottom)
    return wire.get_ur_y() >= pin.get_ur_y() && wire.get_ll_y() < pin.get_ur_y();
  return wire.get_ll_y() <= pin.get_ll_y() && wire.get_ur_y() > pin.get_ll_y();
}

inline PlanarRect ioContactBox(const PGSegment& segment)
{
  const int32_t hw = segment.get_width() / 2;
  return PlanarRect(std::min(segment.get_start_x(), segment.get_end_x()) - hw, std::min(segment.get_start_y(), segment.get_end_y()) - hw,
                    std::max(segment.get_start_x(), segment.get_end_x()) + hw, std::max(segment.get_start_y(), segment.get_end_y()) + hw);
}

inline bool coversStripeCrossSection(const PlanarRect& wire, const PGSegment& stripe)
{
  const auto stripe_box = segmentRect(stripe);
  if (!positiveOverlap(wire, stripe_box))
    return false;
  if (stripe.is_horizontal())
    return wire.get_ll_y() <= stripe_box.get_ll_y() && wire.get_ur_y() >= stripe_box.get_ur_y();
  if (stripe.is_vertical())
    return wire.get_ll_x() <= stripe_box.get_ll_x() && wire.get_ur_x() >= stripe_box.get_ur_x();
  return false;
}

inline int32_t snapIOTangentInside(int32_t value, int32_t low, int32_t high, int32_t width, int32_t grid)
{
  const int32_t min_center = low + width / 2;
  const int32_t max_center = high - width / 2;
  if (min_center > max_center)
    return INT32_MIN;
  int32_t result = FPUTIL.alignDown(value, grid);
  if (result < min_center)
    result = FPUTIL.alignUp(min_center, grid);
  if (result > max_center)
    result = FPUTIL.alignDown(max_center, grid);
  return result >= min_center && result <= max_center ? result : INT32_MIN;
}

inline PlanarCoord ioRouteStart(DieSide side, const InstancePinShape& pin, int32_t width, int32_t tangent, int32_t grid)
{
  const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
  const int32_t tangent_coord = normal_x ? snapIOTangentInside(tangent, pin.get_ll_y(), pin.get_ur_y(), width, grid)
                                         : snapIOTangentInside(tangent, pin.get_ll_x(), pin.get_ur_x(), width, grid);
  if (tangent_coord == INT32_MIN)
    return PlanarCoord(INT32_MIN, INT32_MIN);
  if (side == DieSide::kLeft) {
    const int32_t x = FPUTIL.alignUp(std::max(pin.get_ll_x(), pin.get_ur_x() - width), grid);
    return x < pin.get_ur_x() ? PlanarCoord(x, tangent_coord) : PlanarCoord(INT32_MIN, INT32_MIN);
  }
  if (side == DieSide::kRight) {
    const int32_t x = FPUTIL.alignDown(std::min(pin.get_ur_x(), pin.get_ll_x() + width), grid);
    return x > pin.get_ll_x() ? PlanarCoord(x, tangent_coord) : PlanarCoord(INT32_MIN, INT32_MIN);
  }
  if (side == DieSide::kBottom) {
    const int32_t y = FPUTIL.alignUp(std::max(pin.get_ll_y(), pin.get_ur_y() - width), grid);
    return y < pin.get_ur_y() ? PlanarCoord(tangent_coord, y) : PlanarCoord(INT32_MIN, INT32_MIN);
  }
  const int32_t y = FPUTIL.alignDown(std::min(pin.get_ur_y(), pin.get_ll_y() + width), grid);
  return y > pin.get_ll_y() ? PlanarCoord(tangent_coord, y) : PlanarCoord(INT32_MIN, INT32_MIN);
}

inline PlanarCoord ioInnerBoundaryPoint(DieSide side, const PlanarRect& box, int32_t tangent)
{
  if (side == DieSide::kLeft)
    return PlanarCoord(box.get_ur_x(), tangent);
  if (side == DieSide::kRight)
    return PlanarCoord(box.get_ll_x(), tangent);
  if (side == DieSide::kBottom)
    return PlanarCoord(tangent, box.get_ur_y());
  return PlanarCoord(tangent, box.get_ll_y());
}

inline PlanarCoord directExtensionTarget(DieSide side, const PGSegment& target, const PlanarCoord& start)
{
  const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
  if (target.is_horizontal() && normal_x) {
    return PlanarCoord(side == DieSide::kLeft ? target.get_start_x() : target.get_end_x(), start.get_y());
  }
  if (target.is_vertical() && !normal_x) {
    return PlanarCoord(start.get_x(), side == DieSide::kBottom ? target.get_start_y() : target.get_end_y());
  }
  return PlanarCoord(INT32_MIN, INT32_MIN);
}

inline PlanarCoord bridgeInnerBoundary(DieSide side, const PGSegment& target, const PlanarCoord& start)
{
  if (target.is_horizontal()) {
    const int32_t x_low = target.get_ll_x() + target.get_width() / 2;
    const int32_t x_high = target.get_ur_x() - target.get_width() / 2;
    if (start.get_x() < x_low || start.get_x() > x_high)
      return PlanarCoord(INT32_MIN, INT32_MIN);
    return side == DieSide::kBottom ? PlanarCoord(start.get_x(), target.get_ur_y()) : PlanarCoord(start.get_x(), target.get_ll_y());
  }
  if (target.is_vertical()) {
    const int32_t y_low = target.get_ll_y() + target.get_width() / 2;
    const int32_t y_high = target.get_ur_y() - target.get_width() / 2;
    if (start.get_y() < y_low || start.get_y() > y_high)
      return PlanarCoord(INT32_MIN, INT32_MIN);
    return side == DieSide::kLeft ? PlanarCoord(target.get_ur_x(), start.get_y()) : PlanarCoord(target.get_ll_x(), start.get_y());
  }
  return PlanarCoord(INT32_MIN, INT32_MIN);
}

inline PlanarCoord crossLayerBridgeOuterBoundary(DieSide side, const PGSegment& target, const PlanarCoord& start, int32_t width, int32_t grid)
{
  const PlanarRect target_box = wireRect(target);
  if (target.is_vertical() && (side == DieSide::kLeft || side == DieSide::kRight)) {
    if (start.get_y() - width / 2 < target_box.get_ll_y() || start.get_y() + width / 2 > target_box.get_ur_y()) {
      return PlanarCoord(INT32_MIN, INT32_MIN);
    }
    const int32_t end_x = side == DieSide::kLeft ? FPUTIL.alignUp(target_box.get_ur_x(), grid) : FPUTIL.alignDown(target_box.get_ll_x(), grid);
    return PlanarCoord(end_x, start.get_y());
  }
  if (target.is_horizontal() && (side == DieSide::kBottom || side == DieSide::kTop)) {
    if (start.get_x() - width / 2 < target_box.get_ll_x() || start.get_x() + width / 2 > target_box.get_ur_x()) {
      return PlanarCoord(INT32_MIN, INT32_MIN);
    }
    const int32_t end_y = side == DieSide::kBottom ? FPUTIL.alignUp(target_box.get_ur_y(), grid) : FPUTIL.alignDown(target_box.get_ll_y(), grid);
    return PlanarCoord(start.get_x(), end_y);
  }
  return PlanarCoord(INT32_MIN, INT32_MIN);
}

// Project cut keepouts on the normal axis. A partly obstructed tangent
// can still host a narrower array, so keep the full strip as a last probe
// unless a raw foreign cut or obstruction spans the entire landing.
static PGIntervals onPinIntervals(const PGCutGeometryIndex& cuts, const std::vector<std::string>& layers, const PlanarRect& strip, bool normal_x,
                                  bool forward, int32_t min_depth, int32_t grid, int32_t net)
{
  const int32_t low = normal_x ? strip.get_ll_x() : strip.get_ll_y();
  const int32_t high = normal_x ? strip.get_ur_x() : strip.get_ur_y();
  PGIntervals blocked;
  for (const auto& layer : layers) {
    if (cuts.coversLanding(layer, strip, net))
      return {};
    for (const auto& box : cuts.queryBlockingRects(layer, strip, net)) {
      blocked.emplace_back(normal_x ? box.get_ll_x() : box.get_ll_y(), normal_x ? box.get_ur_x() : box.get_ur_y());
    }
  }
  if (blocked.empty())
    return {{low, high}};
  mergePGIntervals(blocked);
  PGIntervals clean;
  int32_t cursor = low;
  for (auto [begin, end] : blocked) {
    if (cursor < begin)
      clean.emplace_back(cursor, begin);
    cursor = std::max(cursor, end);
  }
  if (cursor < high)
    clean.emplace_back(cursor, high);
  std::sort(clean.begin(), clean.end(), [forward](auto a, auto b) {
    const auto length_a = a.second - a.first, length_b = b.second - b.first;
    return length_a != length_b ? length_a > length_b : (forward ? a.second > b.second : a.first < b.first);
  });

  PGIntervals landings;
  for (auto [begin, end] : clean) {
    // Only the cuts must fit the clean interval. Allow the enclosing metal
    // up to a half landing beyond it, always within the original pin.
    const int32_t lo = FPUTIL.alignDown(std::max(low, begin - min_depth / 2), grid);
    const int32_t hi = FPUTIL.alignUp(std::min(high, end + min_depth / 2), grid);
    if (hi - lo >= min_depth)
      landings.emplace_back(lo, hi);
    // An upper metal OBS can also reach the blocked edge. In that case
    // start the straight wire inside the clean interval without overhang.
    const int32_t inner_lo = FPUTIL.alignUp(begin, grid), inner_hi = FPUTIL.alignDown(end, grid);
    if (inner_hi - inner_lo >= min_depth && (inner_lo != lo || inner_hi != hi))
      landings.emplace_back(inner_lo, inner_hi);
  }
  if (std::find(landings.begin(), landings.end(), std::pair{low, high}) == landings.end())
    landings.emplace_back(low, high);
  return landings;
}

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
  const int32_t configured_bridge_spacing
      = config.pg_io_core_connect.bridge_min_spacing_micron > 0.0
            ? static_cast<int32_t>(std::ceil(config.pg_io_core_connect.bridge_min_spacing_micron * static_cast<double>(database.get_micron_dbu())))
            : 0;
  const int32_t bin_size = std::max(1, 64 * database.get_micron_dbu());
  PGGeometryIndex geometry(bin_size);
  PGCutGeometryIndex cut_geometry(database);
  PGGeometryIndex io_paths(bin_size);
  PGGeometryIndex existing_vias(bin_size);
  const auto bindings = pgPinBindings(database);
  const bool technology_rules = hasTechnologyViaRules();

  auto is_io_core_net = [&](const std::string& net_name) {
    return std::find(config.pg_io_core_connect.nets.begin(), config.pg_io_core_connect.nets.end(), net_name) != config.pg_io_core_connect.nets.end();
  };
  for (auto& segment : database.get_pg_segment_list()) {
    addPGSegmentGeometry(geometry, database, segment, technology_rules);
    if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : viaLayerShapes(segment, technology_rules))
        existing_vias.add(shape.get_layer_name(), shape, -1);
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
  collectIOCorePortTasks(database, config, bindings, stripe_targets, geometry, cut_geometry, technology_rules, tasks, failures);

  auto can_connect_layers = [&](const RoutingLayer& first, const RoutingLayer& second) {
    if (first.get_name() == second.get_name())
      return true;
    const std::string& bottom = first.get_order() < second.get_order() ? first.get_name() : second.get_name();
    const std::string& top = first.get_order() < second.get_order() ? second.get_name() : first.get_name();
    const auto [min_w, min_h] = FPI.getPGViaMinSize(bottom, top);
    if (min_w > 0 && min_h > 0)
      return true;
    if (technology_rules)
      return false;
    if (isLayerPairConfigured(bottom, top))
      return true;
    const int32_t low_order = std::min(first.get_order(), second.get_order());
    const int32_t high_order = std::max(first.get_order(), second.get_order());
    return std::any_of(config.pg_layer_pair_list.begin(), config.pg_layer_pair_list.end(), [&](const PGLayerPair& pair) {
      auto* a = findRoutingLayer(pair.get_first_layer_name());
      auto* b = findRoutingLayer(pair.get_second_layer_name());
      return a && b && std::min(a->get_order(), b->get_order()) <= low_order && high_order <= std::max(a->get_order(), b->get_order());
    });
  };
  std::vector<std::string> contact_details;
  IOCoreRouteStats route_stats;

  enum class StepUp
  {
    kNone,
    kOnPin,
    kMargin
  };
  enum class RouteMode
  {
    kDirectExtension,
    kCrossLayerBridge,
    kStraightBridge,
    kStepUpExtension,
    kStepUpBridge
  };
  const auto route_name = [](RouteMode mode) {
    switch (mode) {
      case RouteMode::kDirectExtension:
        return "direct_extension";
      case RouteMode::kCrossLayerBridge:
        return "cross_layer_bridge";
      case RouteMode::kStraightBridge:
        return "straight_bridge";
      case RouteMode::kStepUpExtension:
        return "step_up_extension";
      case RouteMode::kStepUpBridge:
        return "step_up_bridge";
    }
    return "straight_bridge";
  };

  auto stack_max_width = [&](const RoutingLayer& first, const RoutingLayer& second) {
    const int32_t low_order = std::min(first.get_order(), second.get_order());
    const int32_t high_order = std::max(first.get_order(), second.get_order());
    int32_t cap = INT32_MAX;
    for (const auto& layer : database.get_routing_layer_list()) {
      if (layer.get_order() >= low_order && layer.get_order() <= high_order && layer.get_max_width() > 0) {
        cap = std::min(cap, layer.get_max_width());
      }
    }
    return cap;
  };

  auto access_separation = [&](const RoutingLayer& layer, int32_t width, const PlanarCoord& start, const PlanarCoord& end) {
    const int32_t length = std::abs(end.get_x() - start.get_x()) + std::abs(end.get_y() - start.get_y());
    int32_t separation = std::max({grid, layer.get_io_spacing(), FPI.getRoutingLayerSpacing(layer.get_name(), width, length)});
    const int32_t gap = length - width;
    if (gap > 0 && layer.get_min_enclosed_area() > 0) {
      separation = std::max(separation, static_cast<int32_t>((int64_t(layer.get_min_enclosed_area()) + gap - 1) / gap));
    }
    return std::max(separation, configured_bridge_spacing);
  };
  auto port_satisfied = [&](const IOPortTask& task) {
    const auto& options = config.pg_io_core_connect;
    if (task.contacts < options.min_contacts_per_port)
      return false;
    if (options.require_each_pin_layer) {
      for (const auto& [name, shapes] : task.rails) {
        auto it = task.layers.find(name);
        if (it == task.layers.end() || it->second.count() == 0)
          return false;
      }
    }
    return true;
  };

  for (auto& task : tasks) {
    if (task.outside_core)
      continue;
    auto& instance = *task.instance;
    const auto& net_name = instance.get_io_cell_net_name();
    const int32_t net_idx = task.net_idx;
    const int32_t port = task.port;
    const DieSide side = task.side;
    const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;

    const auto& options = config.pg_io_core_connect;
    const int32_t layer_count = static_cast<int32_t>(task.rails.size());
    std::set<size_t> deferred_stripes;
    const std::set<size_t>* replay_stripes = nullptr;
    auto can_add = [&](const std::string& pin_layer_name, size_t stripe_id) {
      if (replay_stripes && !replay_stripes->contains(stripe_id))
        return false;
      if (options.max_routes_per_stripe > 0 && task.routes_per_stripe[stripe_id] >= options.max_routes_per_stripe)
        return false;
      if (options.max_contacts_per_port > 0 && task.contacts >= options.max_contacts_per_port)
        return false;
      // Until each layer has one stripe, every contact is on a distinct
      // layer. Port collection has already checked the contact limit.
      if (options.require_each_pin_layer && task.contacts < layer_count && task.layers[pin_layer_name].count() > 0) {
        if (options.min_contacts_per_port > layer_count)
          deferred_stripes.insert(stripe_id);
        return false;
      }
      return options.connect_all_legal_stripes || task.contacts < options.min_contacts_per_port
             || (options.require_each_pin_layer && task.layers[pin_layer_name].count() == 0);
    };

    const auto& die = database.get_die();
    auto check_wire = [&](const RoutingLayer& layer, int32_t width, const PlanarCoord& p1, const PlanarCoord& p2, int32_t separation,
                          const PlanarRect* shared_target, bool standalone_min_shape, auto& reject) -> std::optional<PGSegment> {
      if (width < layer.get_min_width() || (layer.get_max_width() > 0 && width > layer.get_max_width())) {
        reject("ILLEGAL_WIDTH");
        return std::nullopt;
      }
      if (width % (2 * grid) != 0) {
        reject("OFF_GRID_WIDTH");
        return std::nullopt;
      }
      if (p1 == p2) {
        reject("ALREADY_TOUCHING");
        return std::nullopt;
      }
      if (p1.get_x() % grid || p1.get_y() % grid || p2.get_x() % grid || p2.get_y() % grid) {
        reject("OFF_GRID_PATH");
        return std::nullopt;
      }
      auto line = makeIOLine(net_name, layer.get_name(), width, p1, p2);
      const PlanarRect box = wireRect(line);
      if (box.get_ll_x() < die.get_ll_x() || box.get_ll_y() < die.get_ll_y() || box.get_ur_x() > die.get_ur_x() || box.get_ur_y() > die.get_ur_y()) {
        reject("OUTSIDE_DIE");
        return std::nullopt;
      }
      const int32_t length = std::abs(p2.get_x() - p1.get_x()) + std::abs(p2.get_y() - p1.get_y());
      if (standalone_min_shape && length < layer.get_min_width()) {
        reject("MIN_AREA");
        return std::nullopt;
      }
      const int64_t area = int64_t(width) * (standalone_min_shape ? length : (length + width));
      if (area < layer.get_min_area()) {
        reject("MIN_AREA");
        return std::nullopt;
      }
      if (!geometry.clear(layer.get_name(), box, net_idx, separation)) {
        reject("FOREIGN_METAL_OR_OBS");
        return std::nullopt;
      }
      if (!io_paths.clear(layer.get_name(), box, -2, separation, shared_target)) {
        reject("BRIDGE_BLOCKED_SPACING");
        return std::nullopt;
      }
      return line;
    };

    auto fit_crossing_via = [&](const RoutingLayer& first_layer, const PlanarRect& first_rect, const RoutingLayer& second_layer,
                                const PlanarRect& second_rect, int32_t same_net_via_clearance, auto& reject) -> std::optional<PGSegment> {
      const bool first_lower = first_layer.get_order() < second_layer.get_order();
      const std::string& bottom_layer = first_lower ? first_layer.get_name() : second_layer.get_name();
      const std::string& top_layer = first_lower ? second_layer.get_name() : first_layer.get_name();
      const PlanarRect& bottom_rect = first_lower ? first_rect : second_rect;
      const PlanarRect& top_rect = first_lower ? second_rect : first_rect;
      const PlanarRect overlap = getOverlapRect(first_rect, second_rect);
      if (overlap.get_width() <= 0 || overlap.get_height() <= 0) {
        reject("CROSS_LAYER_VIA_INFEASIBLE");
        return std::nullopt;
      }

      int32_t via_x = FPUTIL.alignDown((overlap.get_ll_x() + overlap.get_ur_x()) / 2, grid);
      int32_t via_y = FPUTIL.alignDown((overlap.get_ll_y() + overlap.get_ur_y()) / 2, grid);
      int32_t via_w = overlap.get_width();
      int32_t via_h = overlap.get_height();
      const auto [min_w, min_h] = FPI.getPGViaMinSize(bottom_layer, top_layer);
      if (min_w > 0 && min_h > 0) {
        const auto landing = fitLayerCrossingVia(bottom_layer, bottom_rect, top_layer, top_rect, overlap, min_w, min_h, grid);
        if (!landing.has_value()) {
          reject("CROSS_LAYER_VIA_INFEASIBLE");
          return std::nullopt;
        }
        via_x = landing->x;
        via_y = landing->y;
        via_w = landing->width;
        via_h = landing->height;
      } else {
        via_w = FPUTIL.alignDown(via_w, 2 * grid);
        via_h = FPUTIL.alignDown(via_h, 2 * grid);
        if (via_w <= 0 || via_h <= 0) {
          reject("CROSS_LAYER_VIA_INFEASIBLE");
          return std::nullopt;
        }
      }
      PGSegment probe_via;
      probe_via.set_net_name(net_name);
      probe_via.set_type(PGSegmentType::kVia);
      probe_via.set_bottom_layer_name(bottom_layer);
      probe_via.set_top_layer_name(top_layer);
      probe_via.set_start_coord(via_x, via_y);
      probe_via.set_end_coord(via_x, via_y);
      probe_via.set_generated(true);
      if (!fitVia(probe_via, via_w, via_h)) {
        reject("CROSS_LAYER_VIA_INFEASIBLE");
        return std::nullopt;
      }
      auto contained = [](const PlanarRect& inner, const PlanarRect& outer) {
        return inner.get_ll_x() >= outer.get_ll_x() && inner.get_ll_y() >= outer.get_ll_y() && inner.get_ur_x() <= outer.get_ur_x()
               && inner.get_ur_y() <= outer.get_ur_y();
      };
      bool blocked = false;
      auto legal = [&]() {
        const auto metal = viaLayerShapes(probe_via, technology_rules);
        if (metal.empty())
          return false;
        for (const auto& shape : metal) {
          auto* via_layer = findRoutingLayer(shape.get_layer_name());
          if (via_layer == nullptr || (via_layer->get_max_width() > 0 && std::min(shape.get_width(), shape.get_height()) > via_layer->get_max_width())
              || (shape.get_layer_name() == bottom_layer && !contained(shape, bottom_rect))
              || (shape.get_layer_name() == top_layer && !contained(shape, top_rect)))
            return false;
          const int32_t via_spacing = std::max(0, FPI.getRoutingLayerSpacing(via_layer->get_name(), std::min(shape.get_width(), shape.get_height()),
                                                                             std::max(shape.get_width(), shape.get_height())));
          const int32_t via_keepout = std::max(via_spacing, same_net_via_clearance);
          if (!contained(shape, die) || !geometry.clear(shape.get_layer_name(), shape, net_idx, via_spacing)
              || !io_paths.clear(shape.get_layer_name(), shape, -2, via_keepout) || !existing_vias.clear(shape.get_layer_name(), shape, -2, via_keepout)) {
            blocked = true;
            return false;
          }
        }
        if (viaCutsClear(probe_via, cut_geometry, net_idx, technology_rules))
          return true;
        blocked = true;
        return false;
      };
      if (legal()
          || (min_w > 0 && min_h > 0 && retryCrossingVia(probe_via, bottom_rect, top_rect, overlap, min_w, min_h, grid, cut_geometry, net_idx, legal)))
        return probe_via;
      reject(blocked ? "CROSS_LAYER_VIA_BLOCKED" : "CROSS_LAYER_VIA_INFEASIBLE");
      return std::nullopt;
    };

    auto commit_via = [&](const PGSegment& spec) {
      const size_t before_via = database.get_pg_segment_list().size();
      if (!addViaSegment(pg_model, net_name, spec.get_bottom_layer_name(), spec.get_top_layer_name(), "", spec.get_start_x(), spec.get_start_y(),
                         spec.get_via_width(), spec.get_via_height(), false, nullptr, technology_rules, &cut_geometry)) {
        return false;
      }
      if (database.get_pg_segment_list().size() > before_via) {
        PGSegment& added_via = database.get_pg_segment_list().back();
        addPGSegmentCutGeometry(cut_geometry, database, added_via, technology_rules);
        for (const auto& shape : viaLayerShapes(added_via, technology_rules)) {
          geometry.add(shape.get_layer_name(), shape, net_idx);
          io_paths.add(shape.get_layer_name(), shape, -1);
          existing_vias.add(shape.get_layer_name(), shape, -1);
        }
      }
      return true;
    };

    auto commit_wire = [&](PGSegment& line) {
      const PlanarRect box = wireRect(line);
      database.get_pg_segment_list().push_back(line);
      addPGSegmentGeometry(geometry, database, database.get_pg_segment_list().back(), technology_rules);
      io_paths.add(line.get_layer_name(), box, -1);
    };

    auto record_contact = [&](const std::string& pin_layer_name, const RoutingLayer& pin_layer, const std::string& route_layer_name,
                              const IOStripeTarget& target, int32_t pin_width, int32_t route_width, int32_t segments_count, int32_t separation,
                              const PlanarCoord& start, const PlanarCoord& io_inner, const PlanarCoord& end, const PlanarRect& pin_contact_box,
                              const PlanarRect& stripe_contact_box, RouteMode mode, bool has_via) {
      auto& stats = task.layers[pin_layer_name];
      const int32_t tangent = normal_x ? start.get_y() : start.get_x();
      task.access_points[pin_layer_name].push_back({tangent, pin_width, separation});
      ++task.contacts;
      ++task.routes_per_stripe[target.database_index];
      stats.stripes.insert(target.database_index);
      if (mode == RouteMode::kDirectExtension) {
        ++stats.direct;
        ++route_stats.direct_connections;
      } else {
        ++stats.bridge;
        ++route_stats.bridge_connections;
        if (has_via)
          ++route_stats.cross_layer_connections;
      }

      const int32_t pad_x = std::midpoint(start.get_x(), io_inner.get_x());
      const int32_t pad_y = std::midpoint(start.get_y(), io_inner.get_y());
      const auto& box = instance.get_bounding_rect();
      const int64_t center_distance = std::abs(2LL * pad_x - box.get_ll_x() - box.get_ur_x()) + std::abs(2LL * pad_y - box.get_ll_y() - box.get_ur_y());
      const IOPowerLocation candidate{net_name, pin_layer_name, pin_layer.get_order(), pad_x, pad_y, center_distance};
      auto [best, inserted] = pg_model.get_io_power_locations().try_emplace(instance.get_name(), candidate);
      if (!inserted && candidate.preferredTo(best->second))
        best->second = candidate;

      const bool direct_like = mode == RouteMode::kDirectExtension || mode == RouteMode::kStepUpExtension;
      contact_details.push_back(FPUTIL.getString(
          instance.get_name(), "/", instance.get_io_cell_pin_name(), " PORT ", port, " net=", net_name, " mode=", route_name(mode),
          " pin_layer=", pin_layer_name, " route_layer=", route_layer_name, " target_layer=", target.segment.get_layer_name(),
          " lateral_layer=NA stripe_id=", target.database_index, " width=", route_width, " segments=", segments_count, " spacing=", separation, " start=(",
          start.get_x(), ",", start.get_y(), ") end=(", end.get_x(), ",", end.get_y(), ")", " io_inner=(", io_inner.get_x(), ",", io_inner.get_y(), ")",
          " stripe_inner=", direct_like ? std::string("NA") : FPUTIL.getString("(", end.get_x(), ",", end.get_y(), ")"),
          " pin_box=", pin_contact_box.get_ll_x(), ",", pin_contact_box.get_ll_y(), ",", pin_contact_box.get_ur_x(), ",", pin_contact_box.get_ur_y(),
          " stripe_box=", stripe_contact_box.get_ll_x(), ",", stripe_contact_box.get_ll_y(), ",", stripe_contact_box.get_ur_x(), ",",
          stripe_contact_box.get_ur_y()));
    };

    auto try_straight_path = [&](const InstancePinShape& pin, const IOStripeTarget& target, int32_t width, const PlanarCoord& start,
                                 const PlanarCoord& io_inner, const PlanarCoord& end, RouteMode mode) {
      const std::string& pin_layer_name = pin.get_layer_name();
      const std::string& target_layer_name = target.segment.get_layer_name();
      auto& stats = task.layers[pin_layer_name];
      if (!can_add(pin_layer_name, target.database_index))
        return false;
      ++stats.candidates;
      auto reject = [&](const std::string& reason) {
        ++stats.rejected[reason];
        return false;
      };

      auto* route_layer = findRoutingLayer(pin_layer_name);
      auto* target_layer = findRoutingLayer(target_layer_name);
      if (route_layer == nullptr || target_layer == nullptr)
        return reject("PIN_LAYER_UNAVAILABLE");
      const bool cross_layer = mode == RouteMode::kCrossLayerBridge;
      if (!cross_layer && pin_layer_name != target_layer_name)
        return reject("SAME_LAYER_REQUIRED");
      if (!cross_layer && width != target.segment.get_width())
        return reject("ILLEGAL_WIDTH");

      const int32_t first_axis = normal_x ? start.get_x() : start.get_y();
      const int32_t mid_axis = normal_x ? io_inner.get_x() : io_inner.get_y();
      const int32_t last_axis = normal_x ? end.get_x() : end.get_y();
      const bool forward = last_axis > first_axis;
      if (forward ? (mid_axis <= first_axis || last_axis < mid_axis) : (mid_axis >= first_axis || last_axis > mid_axis)) {
        ++route_stats.io_inner_boundary_failures;
        return reject("IO_INNER_BOUNDARY_NOT_REACHED");
      }
      if (mode == RouteMode::kStraightBridge) {
        const int32_t tangent = normal_x ? start.get_y() : start.get_x();
        if (end != ioInnerBoundaryPoint(side, segmentRect(target.segment), tangent)) {
          ++route_stats.stripe_inner_boundary_failures;
          return reject("STRIPE_INNER_BOUNDARY_NOT_REACHED");
        }
      }
      if (io_inner.get_x() % grid || io_inner.get_y() % grid) {
        return reject("OFF_GRID_PATH");
      }

      const int32_t tangent = normal_x ? start.get_y() : start.get_x();
      const int32_t separation = access_separation(*route_layer, width, start, end);
      for (const auto& access : task.access_points[pin_layer_name]) {
        if (std::abs(tangent - access.tangent) < (width + access.width) / 2 + std::max(separation, access.separation)) {
          return reject("ACCESS_SPACING_OR_HOLE_AREA");
        }
      }

      const PlanarRect target_seg_box = segmentRect(target.segment);
      auto line = check_wire(*route_layer, width, start, end, separation, cross_layer ? nullptr : &target_seg_box, false, reject);
      if (!line)
        return false;
      const PlanarRect wire_box = wireRect(*line);
      const int32_t same_net_via_clearance = std::max(
          {separation, route_layer->get_spacing(), target_layer->get_spacing(), route_layer->get_prefer_track_pitch(), target_layer->get_prefer_track_pitch()});
      if (cross_layer && !existing_vias.clear(pin_layer_name, wire_box, -2, same_net_via_clearance)) {
        return reject("SAME_NET_VIA_SPACING");
      }

      const PlanarRect pin_contact_box = segmentRect(*line);
      if (!coversPinCrossSection(pin_contact_box, pin, side)) {
        ++route_stats.pin_cross_section_failures;
        return reject("PIN_CROSS_SECTION_NOT_COVERED");
      }
      const PlanarRect stripe_contact_box = cross_layer ? wire_box : ioContactBox(*line);
      if (!coversStripeCrossSection(stripe_contact_box, target.segment)) {
        ++route_stats.stripe_cross_section_failures;
        return reject("STRIPE_CROSS_SECTION_NOT_COVERED");
      }

      std::optional<PGSegment> target_via;
      if (cross_layer) {
        target_via = fit_crossing_via(*route_layer, wire_box, *target_layer, wireRect(target.segment), same_net_via_clearance, reject);
        if (!target_via || !commit_via(*target_via)) {
          if (target_via)
            return reject("CROSS_LAYER_VIA_INFEASIBLE");
          return false;
        }
      }

      commit_wire(*line);
      record_contact(pin_layer_name, *route_layer, pin_layer_name, target, width, width, 1, separation, start, io_inner, end, pin_contact_box,
                     stripe_contact_box, mode, cross_layer);
      return true;
    };

    auto try_step_up_path = [&](const InstancePinShape& pin, const RoutingLayer& upper_layer, const IOStripeTarget& target, int32_t pin_width,
                                int32_t upper_width, const PlanarCoord& start, const PlanarCoord& io_inner, const PlanarCoord& end, bool collinear_upper,
                                StepUp step_up) {
      const std::string& pin_layer_name = pin.get_layer_name();
      const std::string& upper_layer_name = upper_layer.get_name();
      const std::string& target_layer_name = target.segment.get_layer_name();
      auto& stats = task.layers[pin_layer_name];
      if (!can_add(pin_layer_name, target.database_index))
        return false;
      auto* pin_layer = findRoutingLayer(pin_layer_name);
      auto* target_layer = findRoutingLayer(target_layer_name);
      auto reject = [&](const std::string& reason) {
        ++stats.rejected[reason];
        if (reason == "PIN_CROSS_SECTION_NOT_COVERED")
          ++route_stats.pin_cross_section_failures;
        if (reason == "STRIPE_CROSS_SECTION_NOT_COVERED")
          ++route_stats.stripe_cross_section_failures;
        return false;
      };
      auto reject_before_landing = [&](const std::string& reason) {
        // Pass 3B revisits the same pin/stripe geometry as Pass 3A.
        if (step_up == StepUp::kMargin)
          return false;
        ++stats.candidates;
        if (reason == "IO_INNER_BOUNDARY_NOT_REACHED")
          ++route_stats.io_inner_boundary_failures;
        return reject(reason);
      };
      if (pin_layer == nullptr || target_layer == nullptr)
        return reject_before_landing("PIN_LAYER_UNAVAILABLE");

      const bool cross_target = upper_layer_name != target_layer_name;
      const bool forward = side == DieSide::kLeft || side == DieSide::kBottom;
      const int32_t first_axis = normal_x ? start.get_x() : start.get_y();
      const int32_t io_axis = normal_x ? io_inner.get_x() : io_inner.get_y();
      const int32_t end_axis = normal_x ? end.get_x() : end.get_y();
      if (forward ? (io_axis <= first_axis || end_axis <= io_axis) : (io_axis >= first_axis || end_axis >= io_axis)) {
        return reject_before_landing("IO_INNER_BOUNDARY_NOT_REACHED");
      }

      const auto [min_vw, min_vh] = FPI.getPGViaMinSize(pin_layer_name, upper_layer_name);
      const int32_t overlap_t = std::min(pin_width, upper_width);
      // Keep each orientation's dimensions paired. The smallest viable
      // normal depth works for both the on-pin and margin availability tests.
      int32_t min_via_n = INT32_MAX;
      for (auto [depth, tangent] : {std::pair{min_vw, min_vh}, std::pair{min_vh, min_vw}})
        if (tangent <= overlap_t)
          min_via_n = std::min(min_via_n, std::max(grid, depth));
      if (min_via_n == INT32_MAX)
        return reject_before_landing("CROSS_LAYER_VIA_INFEASIBLE");

      const int32_t tangent = normal_x ? start.get_y() : start.get_x();
      const PlanarRect target_wire_box = wireRect(target.segment);
      const PlanarRect target_seg_box = segmentRect(target.segment);
      const RouteMode mode = collinear_upper ? RouteMode::kStepUpExtension : RouteMode::kStepUpBridge;
      std::string last_reason = "STEP_UP_BLOCKED";
      auto capture_reject = [&](const std::string& reason) { last_reason = reason; };
      auto access_clear = [&](int32_t sep) {
        return std::all_of(task.access_points[pin_layer_name].begin(), task.access_points[pin_layer_name].end(), [&](const auto& access) {
          return std::abs(tangent - access.tangent) >= (pin_width + access.width) / 2 + std::max(sep, access.separation);
        });
      };

      const int32_t pin_sep_est = access_separation(*pin_layer, pin_width, start, io_inner);
      if (!access_clear(pin_sep_est)) {
        return reject_before_landing("ACCESS_SPACING_OR_HOLE_AREA");
      }
      ++stats.candidates;

      auto try_candidate = [&](const std::optional<PlanarCoord>& pin_end, const PlanarCoord& upper_start, const PlanarRect& pin_landing_cap) {
        std::optional<PGSegment> pin_line;
        int32_t pin_sep = pin_sep_est;
        if (pin_end) {
          pin_sep = access_separation(*pin_layer, pin_width, start, *pin_end);
          if (!access_clear(pin_sep)) {
            last_reason = "ACCESS_SPACING_OR_HOLE_AREA";
            return false;
          }
          pin_line = check_wire(*pin_layer, pin_width, start, *pin_end, pin_sep, nullptr, true, capture_reject);
          if (!pin_line)
            return false;
        }

        const int32_t upper_sep = access_separation(upper_layer, upper_width, upper_start, end);
        auto upper_line
            = check_wire(upper_layer, upper_width, upper_start, end, upper_sep, cross_target ? nullptr : &target_seg_box, cross_target, capture_reject);
        if (!upper_line)
          return false;

        const PlanarRect pin_box = pin_line ? wireRect(*pin_line) : pin_landing_cap;
        const PlanarRect upper_wire_box = wireRect(*upper_line);
        const int32_t step_via_clearance = std::max(
            {pin_sep, upper_sep, pin_layer->get_spacing(), upper_layer.get_spacing(), pin_layer->get_prefer_track_pitch(), upper_layer.get_prefer_track_pitch()});
        if ((pin_line && !existing_vias.clear(pin_layer_name, pin_box, -2, step_via_clearance))
            || (cross_target && !existing_vias.clear(upper_layer_name, upper_wire_box, -2, step_via_clearance))) {
          last_reason = "SAME_NET_VIA_SPACING";
          return false;
        }

        const PlanarRect pin_contact_box = pin_line ? segmentRect(*pin_line) : pin_landing_cap;
        if (!coversPinCrossSection(pin_line ? pin_contact_box : upper_wire_box, pin, side)) {
          last_reason = "PIN_CROSS_SECTION_NOT_COVERED";
          return false;
        }
        const PlanarRect stripe_contact_box = cross_target ? upper_wire_box : ioContactBox(*upper_line);
        if (!coversStripeCrossSection(stripe_contact_box, target.segment)) {
          last_reason = "STRIPE_CROSS_SECTION_NOT_COVERED";
          return false;
        }

        auto step_via = fit_crossing_via(*pin_layer, pin_box, upper_layer, upper_wire_box, step_via_clearance, capture_reject);
        if (!step_via)
          return false;

        std::optional<PGSegment> target_via;
        if (cross_target) {
          const int32_t target_via_clearance = std::max(
              {upper_sep, upper_layer.get_spacing(), target_layer->get_spacing(), upper_layer.get_prefer_track_pitch(), target_layer->get_prefer_track_pitch()});
          target_via = fit_crossing_via(upper_layer, upper_wire_box, *target_layer, target_wire_box, target_via_clearance, capture_reject);
          if (!target_via)
            return false;
          if (positiveOverlap(viaFootprint(*step_via), viaFootprint(*target_via))) {
            last_reason = "CROSS_LAYER_VIA_BLOCKED";
            return false;
          }
        }

        if (!commit_via(*step_via) || (target_via && !commit_via(*target_via))) {
          last_reason = "CROSS_LAYER_VIA_INFEASIBLE";
          return false;
        }
        if (pin_line)
          commit_wire(*pin_line);
        commit_wire(*upper_line);
        record_contact(pin_layer_name, *pin_layer, upper_layer_name, target, pin_width, upper_width, pin_line ? 2 : 1, pin_sep,
                       pin_line ? start : upper_start, io_inner, end, pin_contact_box, stripe_contact_box, mode, true);
        return true;
      };

      const auto cut_layers = FPI.getPGViaCutLayerNames(pin_layer_name, upper_layer_name);
      if (step_up == StepUp::kOnPin) {
        const int32_t low = FPUTIL.alignUp(normal_x ? pin.get_ll_x() : pin.get_ll_y(), grid);
        const int32_t high = FPUTIL.alignDown(normal_x ? pin.get_ur_x() : pin.get_ur_y(), grid);
        if (high - low < min_via_n)
          return reject("CROSS_LAYER_VIA_INFEASIBLE");
        auto landing = [&](int32_t lo, int32_t hi) {
          return normal_x ? PlanarRect(lo, tangent - overlap_t / 2, hi, tangent + overlap_t / 2)
                          : PlanarRect(tangent - overlap_t / 2, lo, tangent + overlap_t / 2, hi);
        };
        const auto intervals = onPinIntervals(cut_geometry, cut_layers, landing(low, high), normal_x, forward, min_via_n, grid, net_idx);
        if (intervals.empty())
          return reject("CROSS_LAYER_VIA_BLOCKED");
        for (auto [lo, hi] : intervals) {
          const int32_t back = forward ? lo : hi;
          const PlanarCoord upper_on_pin = normal_x ? PlanarCoord(back, tangent) : PlanarCoord(tangent, back);
          if (try_candidate(std::nullopt, upper_on_pin, landing(lo, hi)))
            return true;
        }
        return reject(last_reason);
      }

      // Priority 2: Fall back to stepping up inside the IO-to-core margin only if
      // the IO pin itself is too shallow or obstructed on upper layers.
      const auto& core = database.get_core();
      const int32_t core_axis = normal_x ? (forward ? core.get_ll_x() : core.get_ur_x()) : (forward ? core.get_ll_y() : core.get_ur_y());
      const int32_t target_near_axis
          = normal_x ? (forward ? target_wire_box.get_ll_x() : target_wire_box.get_ur_x()) : (forward ? target_wire_box.get_ll_y() : target_wire_box.get_ur_y());
      const int32_t margin_min = FPUTIL.alignUp(forward ? io_axis : std::max(core_axis, target_near_axis), grid);
      const int32_t margin_max = FPUTIL.alignDown(forward ? std::min(core_axis, target_near_axis) : io_axis, grid);
      const int32_t avail_margin = margin_max - margin_min;
      if (avail_margin < min_via_n)
        return reject("CROSS_LAYER_VIA_INFEASIBLE");
      const int32_t desired = FPUTIL.alignUp(std::max({overlap_t, min_via_n, pin_layer->get_min_width(), upper_layer.get_min_width()}), 2 * grid);
      const int32_t full_depth = std::min(desired, avail_margin);
      const int32_t min_depth = FPUTIL.alignUp(min_via_n, grid);
      int32_t cut_spacing = 0;
      for (const auto& layer : cut_layers) {
        const auto rule = FPI.getCutLayerSpacingRule(layer);
        cut_spacing = std::max({cut_spacing, rule.diff_net, rule.prl_spacing});
      }
      auto try_margin = [&](int32_t overlap_n) {
        const int32_t low_min = margin_min;
        const int32_t low_max = margin_max - overlap_n;
        std::vector<int32_t> candidate_lows;
        auto push_low = [&](int32_t raw) {
          const int32_t snapped = std::clamp(FPUTIL.alignDown(raw, grid), low_min, low_max);
          if (snapped % grid == 0 && std::find(candidate_lows.begin(), candidate_lows.end(), snapped) == candidate_lows.end()) {
            candidate_lows.push_back(snapped);
          }
        };
        push_low(std::midpoint(low_min, low_max));
        push_low(low_min + (low_max - low_min) / 4);
        push_low(low_max - (low_max - low_min) / 4);
        const auto pad_edge = ioInnerBoundaryPoint(side, instance.get_bounding_rect(), tangent);
        for (int32_t edge : {io_axis, normal_x ? pad_edge.get_x() : pad_edge.get_y()})
          push_low(forward ? FPUTIL.alignUp(edge + cut_spacing, grid) : edge - cut_spacing - overlap_n);
        // A flush macro can require the pin wire to stop short of the core.
        push_low(forward ? low_max - pin_sep_est : FPUTIL.alignUp(low_min + pin_sep_est, grid));
        push_low(low_min);
        push_low(low_max);

        for (int32_t step_low : candidate_lows) {
          const int32_t step_high = step_low + overlap_n;
          const PlanarCoord pin_end = normal_x ? PlanarCoord(forward ? step_high : step_low, tangent) : PlanarCoord(tangent, forward ? step_high : step_low);
          const PlanarCoord upper_start
              = normal_x ? PlanarCoord(forward ? step_low : step_high, tangent) : PlanarCoord(tangent, forward ? step_low : step_high);
          if (try_candidate(pin_end, upper_start, PlanarRect())) {
            return true;
          }
        }
        return false;
      };
      if (try_margin(full_depth) || (min_depth < full_depth && try_margin(min_depth)))
        return true;
      return reject(last_reason);
    };

    auto normal_gap_to_stripe = [&](const InstancePinShape& pin, const PGSegment& stripe) -> int64_t {
      const PlanarRect stripe_box = wireRect(stripe);
      const auto [pin_low, pin_high] = normal_x ? std::pair{pin.get_ll_y(), pin.get_ur_y()} : std::pair{pin.get_ll_x(), pin.get_ur_x()};
      const auto [stripe_low, stripe_high]
          = normal_x ? std::pair{stripe_box.get_ll_y(), stripe_box.get_ur_y()} : std::pair{stripe_box.get_ll_x(), stripe_box.get_ur_x()};
      if (std::max(pin_low, stripe_low) >= std::min(pin_high, stripe_high)) {
        return INT64_MAX;
      }
      if (side == DieSide::kLeft)
        return stripe_box.get_ll_x() >= pin.get_ur_x() ? stripe_box.get_ll_x() - pin.get_ur_x() : INT64_MAX;
      if (side == DieSide::kRight)
        return pin.get_ll_x() >= stripe_box.get_ur_x() ? pin.get_ll_x() - stripe_box.get_ur_x() : INT64_MAX;
      if (side == DieSide::kBottom)
        return stripe_box.get_ll_y() >= pin.get_ur_y() ? stripe_box.get_ll_y() - pin.get_ur_y() : INT64_MAX;
      return pin.get_ll_y() >= stripe_box.get_ur_y() ? pin.get_ll_y() - stripe_box.get_ur_y() : INT64_MAX;
    };

    auto run_collinear_targets = [&](const RoutingLayer& pin_layer, const RoutingLayer& route_layer, StepUp step) {
      const bool step_up = step != StepUp::kNone;
      const std::string& pin_layer_name = pin_layer.get_name();
      auto found = task.targets->find(route_layer.get_name());
      if (found == task.targets->end())
        return;
      const int32_t pin_cap = step_up ? stack_max_width(pin_layer, route_layer) : INT32_MAX;
      const auto& rails = task.rails.at(pin_layer_name);
      for (const auto& target : found->second) {
        const bool perpendicular = normal_x ? target.segment.is_horizontal() : target.segment.is_vertical();
        if (!perpendicular || !can_add(pin_layer_name, target.database_index))
          continue;
        const int32_t route_w = target.segment.get_width();
        if (step_up && (route_w < route_layer.get_min_width() || (route_layer.get_max_width() > 0 && route_w > route_layer.get_max_width())))
          continue;
        const int32_t desired_pin_w = step_up ? FPUTIL.alignDown(std::min(route_w, pin_cap), 2 * grid) : route_w;
        for (const auto& pin : rails) {
          const int32_t pin_w = pinRouteWidth(pin, side, &pin_layer, desired_pin_w);
          if (pin_w == 0) {
            if (step != StepUp::kMargin)
              ++task.layers[pin_layer_name].rejected["PIN_NARROWER_THAN_STRIPE"];
            continue;
          }
          const int32_t low = normal_x ? pin.get_ll_y() : pin.get_ll_x();
          const int32_t high = normal_x ? pin.get_ur_y() : pin.get_ur_x();
          const int32_t half = std::max(pin_w, route_w) / 2;
          const int32_t first = FPUTIL.alignUp(low + half, grid);
          const int32_t last = FPUTIL.alignDown(high - half, grid);
          const int32_t coordinate = normal_x ? target.segment.get_start_y() : target.segment.get_start_x();
          if (coordinate < first || coordinate > last)
            continue;
          const auto start = ioRouteStart(side, pin, pin_w, coordinate, grid);
          if (start.get_x() == INT32_MIN || start.get_y() == INT32_MIN)
            continue;
          const auto io_inner = ioInnerBoundaryPoint(side, pin, normal_x ? start.get_y() : start.get_x());
          const auto end = directExtensionTarget(side, target.segment, start);
          if (end.get_x() == INT32_MIN || end.get_y() == INT32_MIN)
            continue;
          if (step_up) {
            try_step_up_path(pin, route_layer, target, pin_w, route_w, start, io_inner, end, true, step);
          } else {
            try_straight_path(pin, target, pin_w, start, io_inner, end, RouteMode::kDirectExtension);
          }
        }
      }
    };

    auto run_parallel_targets = [&](const RoutingLayer& pin_layer, const RoutingLayer& route_layer, const RoutingLayer& target_layer, StepUp step) {
      const bool step_up = step != StepUp::kNone;
      const std::string& pin_layer_name = pin_layer.get_name();
      const bool cross_target = route_layer.get_name() != target_layer.get_name();
      std::vector<IOStripeTarget> targets;
      for (const auto& t : task.targets->at(target_layer.get_name())) {
        if (normal_x ? t.segment.is_vertical() : t.segment.is_horizontal())
          targets.push_back(t);
      }
      const int32_t route_target_cap = cross_target ? stack_max_width(route_layer, target_layer) : INT32_MAX;
      const int32_t pin_route_cap = step_up ? stack_max_width(pin_layer, route_layer) : INT32_MAX;

      for (const auto& pin : task.rails.at(pin_layer_name)) {
        std::stable_sort(targets.begin(), targets.end(), [&](const IOStripeTarget& a, const IOStripeTarget& b) {
          return normal_gap_to_stripe(pin, a.segment) < normal_gap_to_stripe(pin, b.segment);
        });
        int64_t depth_cap = INT64_MAX;
        if (!cross_target) {
          for (const auto& candidate : targets)
            depth_cap = std::min(depth_cap, normal_gap_to_stripe(pin, candidate.segment));
        }
        for (const auto& target : targets) {
          const int64_t gap = normal_gap_to_stripe(pin, target.segment);
          if (gap == INT64_MAX || gap > depth_cap)
            break;
          if (!can_add(pin_layer_name, target.database_index))
            continue;

          const int32_t route_w
              = cross_target ? FPUTIL.alignDown(std::min(target.segment.get_width(), route_target_cap), 2 * grid) : target.segment.get_width();
          if (step_up && (route_w < route_layer.get_min_width() || (route_layer.get_max_width() > 0 && route_w > route_layer.get_max_width())))
            continue;
          const int32_t desired_pin_w = step_up ? FPUTIL.alignDown(std::min(route_w, pin_route_cap), 2 * grid) : route_w;
          const int32_t pin_w = pinRouteWidth(pin, side, &pin_layer, desired_pin_w);
          if (pin_w == 0) {
            if (step != StepUp::kMargin)
              ++task.layers[pin_layer_name].rejected["PIN_NARROWER_THAN_STRIPE"];
            continue;
          }
          const PlanarRect target_box = wireRect(target.segment);
          const int32_t pin_low = normal_x ? pin.get_ll_y() : pin.get_ll_x();
          const int32_t pin_high = normal_x ? pin.get_ur_y() : pin.get_ur_x();
          const bool clamp_to_target = step_up || cross_target;
          const int32_t low = clamp_to_target ? std::max(pin_low, normal_x ? target_box.get_ll_y() : target_box.get_ll_x()) : pin_low;
          const int32_t high = clamp_to_target ? std::min(pin_high, normal_x ? target_box.get_ur_y() : target_box.get_ur_x()) : pin_high;
          const int32_t half = std::max(pin_w, route_w) / 2;
          const int32_t first = FPUTIL.alignUp(low + half, grid);
          const int32_t last = FPUTIL.alignDown(high - half, grid);
          if (first > last)
            continue;

          const int32_t separation = std::max({grid, pin_layer.get_io_spacing(), route_layer.get_io_spacing(), configured_bridge_spacing});
          const int32_t accept_step = FPUTIL.alignUp(std::max(pin_w, route_w) + separation, grid);
          const int32_t fine_step = std::max(grid, FPUTIL.alignUp(std::max({grid, pin_layer.get_spacing(), route_layer.get_spacing()}) / 2, grid));
          const int32_t reject_step = clamp_to_target ? fine_step : accept_step;
          bool any_on_target = false;
          for (int64_t tangent = first; tangent <= last;) {
            if (!can_add(pin_layer_name, target.database_index))
              break;
            const auto start = ioRouteStart(side, pin, pin_w, static_cast<int32_t>(tangent), grid);
            if (start.get_x() == INT32_MIN || start.get_y() == INT32_MIN) {
              tangent += reject_step;
              continue;
            }
            const auto io_inner = ioInnerBoundaryPoint(side, pin, normal_x ? start.get_y() : start.get_x());
            const auto end
                = cross_target ? crossLayerBridgeOuterBoundary(side, target.segment, start, route_w, grid) : bridgeInnerBoundary(side, target.segment, start);
            if (end.get_x() == INT32_MIN || end.get_y() == INT32_MIN) {
              if (step != StepUp::kMargin)
                ++task.layers[pin_layer_name].rejected["NO_STRAIGHT_PATH"];
              tangent += reject_step;
              continue;
            }
            const bool ok = step_up ? try_step_up_path(pin, route_layer, target, pin_w, route_w, start, io_inner, end, false, step)
                                    : try_straight_path(pin, target, pin_w, start, io_inner, end,
                                                        cross_target ? RouteMode::kCrossLayerBridge : RouteMode::kStraightBridge);
            any_on_target |= ok;
            tangent += ok ? accept_step : reject_step;
          }
          if (cross_target && any_on_target)
            depth_cap = gap;
        }
      }
    };

    // Preserve the original route and stripe IDs across all passes. Layer
    // references stay valid while the port's wires and vias are appended.
    struct RouteChoice
    {
      const RoutingLayer& pin;
      const RoutingLayer& route;
      const RoutingLayer* parallel_target;  // Null for a collinear extension.
      StepUp step;
    };
    std::vector<std::pair<RouteChoice, std::set<size_t>>> deferred;
    auto run_targets = [&](const RouteChoice& choice) {
      if (choice.parallel_target)
        run_parallel_targets(choice.pin, choice.route, *choice.parallel_target, choice.step);
      else
        run_collinear_targets(choice.pin, choice.route, choice.step);
    };
    auto run_choice = [&](const RouteChoice& choice) {
      run_targets(choice);
      if (!deferred_stripes.empty())
        deferred.emplace_back(choice, std::exchange(deferred_stripes, {}));

      // Fill the remaining quota in preference order as soon as every
      // required layer has a contact, even when bridging is disabled.
      if (deferred.empty() || task.contacts < layer_count || task.contacts >= options.min_contacts_per_port)
        return;
      for (const auto& [pending, stripes] : deferred) {
        replay_stripes = &stripes;
        run_targets(pending);
        if (port_satisfied(task))
          break;
      }
      replay_stripes = nullptr;
      deferred.clear();
    };

    // Pass 1: Same-layer collinear direct extensions (zero vias).
    if (config.pg_io_core_connect.allow_direct_extension) {
      for (const auto& [layer_name, rails] : task.rails) {
        if (auto* layer = findRoutingLayer(layer_name))
          run_choice({*layer, *layer, nullptr, StepUp::kNone});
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
        if (pin_layer == nullptr)
          continue;
        for (const auto& [target_layer_name, targets] : *task.targets) {
          if (targets.empty())
            continue;
          auto* target_layer = findRoutingLayer(target_layer_name);
          if (target_layer == nullptr || !can_connect_layers(*pin_layer, *target_layer))
            continue;
          const bool has_parallel = std::any_of(targets.begin(), targets.end(),
                                                [&](const IOStripeTarget& t) { return normal_x ? t.segment.is_vertical() : t.segment.is_horizontal(); });
          if (!has_parallel)
            continue;
          const int32_t same = pin_layer_name == target_layer_name ? 1 : 0;
          const int32_t non_pref = pin_layer->get_prefer_direction() == desired_dir ? 0 : 1;
          if (same == 0 && non_pref != 0)
            continue;
          pairs.push_back(
              {same, non_pref, std::abs(pin_layer->get_order() - target_layer->get_order()), -pin_layer->get_order(), pin_layer_name, target_layer_name});
        }
      }
      std::sort(pairs.begin(), pairs.end());

      for (const auto& pair : pairs) {
        if (port_satisfied(task) && (!config.pg_io_core_connect.require_each_pin_layer || task.layers[pair.pin_layer].count() > 0))
          continue;
        auto* pin_layer = findRoutingLayer(pair.pin_layer);
        auto* target_layer = findRoutingLayer(pair.target_layer);
        if (pin_layer != nullptr && target_layer != nullptr)
          run_choice({*pin_layer, *pin_layer, target_layer, StepUp::kNone});
      }
    }

    // Pass 3 keeps a single tangent from the pin through the upper wire.
    if (config.pg_io_core_connect.allow_bridge && !port_satisfied(task)) {
      struct StepUpChoice
      {
        int32_t mode_rank = 0;
        int32_t pin_non_pref = 0;
        int32_t step_jump = 0;
        int32_t target_jump = 0;
        int32_t neg_pin_order = 0;
        bool collinear = false;
        std::string pin_layer;
        std::string upper_layer;
        std::string target_layer;
        auto rank(StepUp step) const
        {
          // Only the margin fallback runs a wire on the pin layer.
          const auto priority = step == StepUp::kOnPin ? std::tuple{step_jump, target_jump, neg_pin_order, pin_non_pref}
                                                       : std::tuple{pin_non_pref, step_jump, target_jump, neg_pin_order};
          return std::tuple_cat(std::tie(mode_rank), priority, std::tie(pin_layer, upper_layer, target_layer));
        }
      };
      std::vector<StepUpChoice> choices;
      const Direction desired_dir = normal_x ? Direction::kHorizontal : Direction::kVertical;
      for (const auto& [pin_layer_name, rails] : task.rails) {
        auto* pin_layer = findRoutingLayer(pin_layer_name);
        if (pin_layer == nullptr)
          continue;
        const int32_t pin_non_pref = pin_layer->get_prefer_direction() == desired_dir ? 0 : 1;
        for (const auto& upper_layer : database.get_routing_layer_list()) {
          if (upper_layer.get_order() <= pin_layer->get_order() || !can_connect_layers(*pin_layer, upper_layer))
            continue;
          const bool upper_pref = upper_layer.get_prefer_direction() == desired_dir;
          for (const auto& [target_layer_name, targets] : *task.targets) {
            if (targets.empty())
              continue;
            auto* target_layer = findRoutingLayer(target_layer_name);
            if (target_layer == nullptr || target_layer->get_order() < upper_layer.get_order() || !can_connect_layers(upper_layer, *target_layer))
              continue;
            const bool same_upper_target = upper_layer.get_name() == target_layer_name;
            const bool has_perpendicular = same_upper_target && std::any_of(targets.begin(), targets.end(), [&](const IOStripeTarget& t) {
                                             return normal_x ? t.segment.is_horizontal() : t.segment.is_vertical();
                                           });
            const bool has_parallel = std::any_of(targets.begin(), targets.end(),
                                                  [&](const IOStripeTarget& t) { return normal_x ? t.segment.is_vertical() : t.segment.is_horizontal(); });
            if (has_perpendicular) {
              choices.push_back({upper_pref ? 0 : 2, pin_non_pref, upper_layer.get_order() - pin_layer->get_order(), 0, -pin_layer->get_order(), true,
                                 pin_layer_name, upper_layer.get_name(), target_layer_name});
            }
            if (has_parallel && (same_upper_target || upper_pref)) {
              choices.push_back({same_upper_target ? 3 : 1, pin_non_pref, upper_layer.get_order() - pin_layer->get_order(),
                                 target_layer->get_order() - upper_layer.get_order(), -pin_layer->get_order(), false, pin_layer_name, upper_layer.get_name(),
                                 target_layer_name});
            }
          }
        }
      }
      // Pass 3A exhausts on-pin choices before Pass 3B can enter the margin.
      for (StepUp step : {StepUp::kOnPin, StepUp::kMargin}) {
        std::sort(choices.begin(), choices.end(), [step](const auto& a, const auto& b) { return a.rank(step) < b.rank(step); });
        for (const auto& choice : choices) {
          if (port_satisfied(task))
            break;
          if (options.require_each_pin_layer && task.contacts >= options.min_contacts_per_port && task.layers[choice.pin_layer].count() > 0)
            continue;
          run_choice({*findRoutingLayer(choice.pin_layer), *findRoutingLayer(choice.upper_layer),
                      choice.collinear ? nullptr : findRoutingLayer(choice.target_layer), step});
        }
      }
    }
  }

  reportIOCoreConnect(config, tasks, failures, route_stats, contact_details);
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void reportIOCoreConnect(const Config& config, std::vector<IOPortTask>& tasks, std::vector<IOCoreFailure>& failures, const IOCoreRouteStats& stats,
                         const std::vector<std::string>& contact_details)
{
  std::vector<std::string> layer_details;
  int32_t connected_ports = 0;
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
      std::string detail = FPUTIL.getString(terminal, " policy=straight outside_core_range=", task.outside_core, " layer=", layer, " rails=", rails.size(),
                                            " routes=", stats.count(), " stripes=", stats.stripes.size(), " direct=", stats.direct, " bridge=", stats.bridge,
                                            " candidates=", stats.candidates);
      for (const auto& [reason, count] : stats.rejected)
        detail += FPUTIL.getString(" ", reason, "=", count);
      layer_details.push_back(std::move(detail));
    }
    if (task.contacts < config.pg_io_core_connect.min_contacts_per_port) {
      failures.push_back({terminal, "INSUFFICIENT_CONTACTS"});
      complete = false;
    }
    if (task.contacts > 0)
      ++ports_with_any_contact;
    if (complete)
      ++connected_ports;
  }
  std::set<std::string> unresolved, outside_core_instances;
  for (const auto& failure : failures)
    unresolved.insert(failure.terminal);
  for (const auto& task : tasks)
    if (task.outside_core)
      outside_core_instances.insert(task.instance->get_name());

  FPLOG.info(Loc::current(), "IO core PG: ", connected_ports, " connected ports, ", unresolved.size(), " unresolved ports, ", ports_with_any_contact,
             " ports with any contact (direct=", stats.direct_connections, ", bridge=", stats.bridge_connections,
             ", cross_layer=", stats.cross_layer_connections, ", out_of_core_cells=", outside_core_instances.size(), ").");
  if (!config.pg_temp_directory_path.empty()) {
    std::ofstream report(config.pg_temp_directory_path + "/io_core_connect.rpt");
    report << "Connected ports: " << connected_ports << "\nUnresolved ports: " << unresolved.size() << "\nPorts with any contact: " << ports_with_any_contact
           << "\nDirect connections: " << stats.direct_connections << "\nBridge connections: " << stats.bridge_connections
           << "\nCross-layer bridge connections: " << stats.cross_layer_connections << "\nOut-of-core IO cells: " << outside_core_instances.size()
           << "\nPin cross-section failures: " << stats.pin_cross_section_failures << "\nStripe cross-section failures: " << stats.stripe_cross_section_failures
           << "\nIO inner-boundary failures: " << stats.io_inner_boundary_failures
           << "\nStripe inner-boundary failures: " << stats.stripe_inner_boundary_failures << "\n";
    for (const auto& failure : failures)
      report << failure.terminal << " " << failure.reason << "\n";
    report << "[layers]\n";
    for (const auto& detail : layer_details)
      report << detail << "\n";
    report << "[contacts: DBU]\n";
    for (const auto& contact : contact_details)
      report << contact << "\n";
  }
  if (!failures.empty()) {
    if (config.pg_io_core_connect.fail_on_unresolved)
      FPLOG.error(Loc::current(), "IO core PG incomplete: ", unresolved.size(), " ports. See io_core_connect.rpt.");
    else
      FPLOG.warn(Loc::current(), "IO core PG incomplete: ", unresolved.size(), " ports; continuing. See io_core_connect.rpt.");
  }
}

}  // namespace ifp

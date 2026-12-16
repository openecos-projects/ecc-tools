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
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "Database.hpp"
#include "FPInterface.hpp"
#include "InstancePinShape.hpp"
#include "PGModel.hpp"
#include "PGSegment.hpp"
#include "PlanarRect.hpp"
#include "Row.hpp"
#include "Utility.hpp"

namespace ifp {

// A small per-layer spatial index keeps pin-access checks independent of mesh size.
class PGGeometryIndex
{
 public:
  explicit PGGeometryIndex(int32_t bin_size) : _bin_size(std::max(1, bin_size)) {}

  void add(const std::string& layer, const PlanarRect& rect, int32_t net, int32_t owner = -1)
  {
    visit(rect, [&](int32_t x, int32_t y) { _layers[layer][key(x, y)].push_back({rect, net, owner}); });
  }

  std::set<int32_t> touching(const std::string& layer, const PlanarRect& rect) const { return contacts(layer, rect, std::nullopt); }

  std::set<int32_t> touchingOwners(const std::string& layer, const PlanarRect& rect, int32_t net) const { return contacts(layer, rect, net); }

  bool clear(const std::string& layer, const PlanarRect& rect, int32_t net, int32_t spacing, const PlanarRect* shared_contact = nullptr,
             int32_t ignore_owner = -1, int32_t* blocking_net = nullptr) const
  {
    auto layer_it = _layers.find(layer);
    if (layer_it == _layers.end()) {
      return true;
    }
    PlanarRect query(rect.get_ll_x() - spacing, rect.get_ll_y() - spacing, rect.get_ur_x() + spacing, rect.get_ur_y() + spacing);
    bool clear = true;
    visit(query, [&](int32_t x, int32_t y) {
      if (!clear) {
        return;
      }
      auto bin = layer_it->second.find(key(x, y));
      if (bin == layer_it->second.end()) {
        return;
      }
      for (const auto& obstacle : bin->second) {
        const auto& box = obstacle.rect;
        // Callers may authorize their own OBS on the active pin layer.
        // Signal pins and foreign PG pins carry no exemptible owner.
        const bool ignored_obstruction = ignore_owner >= 0 && obstacle.owner == ignore_owner && obstacle.net < 0;
        if (obstacle.net != net && !ignored_obstruction && std::max(query.get_ll_x(), box.get_ll_x()) < std::min(query.get_ur_x(), box.get_ur_x())
            && std::max(query.get_ll_y(), box.get_ll_y()) < std::min(query.get_ur_y(), box.get_ur_y())) {
          // Independent IO paths may meet inside their destination stripe.
          // An overlapping trunk outside that stripe is still rejected.
          if (shared_contact) {
            auto outside_contact = [&](const PlanarRect& r) {
              const int32_t lx = std::max(r.get_ll_x(), shared_contact->get_ll_x());
              const int32_t ly = std::max(r.get_ll_y(), shared_contact->get_ll_y());
              const int32_t ux = std::min(r.get_ur_x(), shared_contact->get_ur_x());
              const int32_t uy = std::min(r.get_ur_y(), shared_contact->get_ur_y());
              if (lx >= ux || ly >= uy)
                return std::vector<PlanarRect>{r};
              std::vector<PlanarRect> pieces;
              if (r.get_ll_x() < lx)
                pieces.emplace_back(r.get_ll_x(), r.get_ll_y(), lx, r.get_ur_y());
              if (ux < r.get_ur_x())
                pieces.emplace_back(ux, r.get_ll_y(), r.get_ur_x(), r.get_ur_y());
              if (r.get_ll_y() < ly)
                pieces.emplace_back(lx, r.get_ll_y(), ux, ly);
              if (uy < r.get_ur_y())
                pieces.emplace_back(lx, uy, ux, r.get_ur_y());
              return pieces;
            };
            bool separated = true;
            for (const auto& a : outside_contact(rect)) {
              for (const auto& b : outside_contact(box)) {
                if (a.get_ll_x() - spacing < b.get_ur_x() && b.get_ll_x() < a.get_ur_x() + spacing && a.get_ll_y() - spacing < b.get_ur_y()
                    && b.get_ll_y() < a.get_ur_y() + spacing)
                  separated = false;
              }
            }
            if (separated)
              continue;
          }
          if (blocking_net != nullptr) {
            *blocking_net = obstacle.net;
          }
          clear = false;
          break;
        }
      }
    });
    return clear;
  }

 private:
  struct Obstacle
  {
    PlanarRect rect;
    int32_t net;
    int32_t owner = -1;
  };
  std::set<int32_t> contacts(const std::string& layer, const PlanarRect& rect, std::optional<int32_t> net) const
  {
    std::set<int32_t> result;
    auto layer_it = _layers.find(layer);
    if (layer_it == _layers.end()) {
      return result;
    }
    visit(rect, [&](int32_t x, int32_t y) {
      auto bin = layer_it->second.find(key(x, y));
      if (bin == layer_it->second.end()) {
        return;
      }
      for (const auto& obstacle : bin->second) {
        if (net && obstacle.net != *net) {
          continue;
        }
        const auto& box = obstacle.rect;
        const int32_t dx = std::min(rect.get_ur_x(), box.get_ur_x()) - std::max(rect.get_ll_x(), box.get_ll_x());
        const int32_t dy = std::min(rect.get_ur_y(), box.get_ur_y()) - std::max(rect.get_ll_y(), box.get_ll_y());
        if (dx >= 0 && dy >= 0 && (dx > 0 || dy > 0)) {
          result.insert(net ? obstacle.owner : obstacle.net);
        }
      }
    });
    return result;
  }

  static uint64_t key(int32_t x, int32_t y) { return (uint64_t(uint32_t(x)) << 32) | uint32_t(y); }
  int32_t bin(int32_t coord) const { return coord >= 0 ? coord / _bin_size : (coord + 1) / _bin_size - 1; }
  template <typename Fn>
  void visit(const PlanarRect& rect, Fn fn) const
  {
    for (int32_t x = bin(rect.get_ll_x()); x <= bin(rect.get_ur_x()); ++x) {
      for (int32_t y = bin(rect.get_ll_y()); y <= bin(rect.get_ur_y()); ++y) {
        fn(x, y);
      }
    }
  }
  int32_t _bin_size;
  std::map<std::string, std::unordered_map<uint64_t, std::vector<Obstacle>>> _layers;
};

inline PlanarRect segmentRect(const PGSegment& segment)
{
  return {segment.get_ll_x(), segment.get_ll_y(), segment.get_ur_x(), segment.get_ur_y()};
}

inline PlanarRect wireRect(const PGSegment& segment)
{
  if (segment.is_horizontal()) {
    return {std::min(segment.get_start_x(), segment.get_end_x()), segment.get_start_y() - segment.get_width() / 2,
            std::max(segment.get_start_x(), segment.get_end_x()), segment.get_start_y() + segment.get_width() / 2};
  }
  if (segment.is_vertical()) {
    return {segment.get_start_x() - segment.get_width() / 2, std::min(segment.get_start_y(), segment.get_end_y()),
            segment.get_start_x() + segment.get_width() / 2, std::max(segment.get_start_y(), segment.get_end_y())};
  }
  return segmentRect(segment);
}

inline bool hasTechnologyViaRules()
{
  const auto& pairs = FPDM.getConfig().pg_layer_pair_list;
  return std::any_of(pairs.begin(), pairs.end(), [](const PGLayerPair& pair) {
    return FPI.getPGViaMinSize(pair.get_first_layer_name(), pair.get_second_layer_name()) != std::make_pair(0, 0);
  });
}

inline PlanarRect viaFootprint(const PGSegment& via)
{
  const int32_t x = via.get_start_x();
  const int32_t y = via.get_start_y();
  const int32_t width = via.get_via_width();
  const int32_t height = via.get_via_height();
  return {x - width / 2, y - height / 2, x + (width - width / 2), y + (height - height / 2)};
}

inline std::vector<InstancePinShape> viaLayerShapes(PGSegment& via, bool technology_rules)
{
  auto shapes = FPI.getPGViaShapes(via);
  if (shapes.empty() && !technology_rules && via.get_via_width() > 0 && via.get_via_height() > 0
      && FPI.getPGViaMinSize(via.get_bottom_layer_name(), via.get_top_layer_name()) == std::make_pair(0, 0)) {
    const auto footprint = viaFootprint(via);
    for (const auto& layer : {via.get_bottom_layer_name(), via.get_top_layer_name(), via.get_cut_layer_name()}) {
      if (!layer.empty()) {
        InstancePinShape& shape = shapes.emplace_back();
        shape.set_layer_name(layer);
        shape.set_rect(footprint.get_ll_x(), footprint.get_ll_y(), footprint.get_ur_x(), footprint.get_ur_y());
      }
    }
  }
  return shapes;
}

using PGPinBindings = std::map<std::pair<std::string, std::string>, int32_t>;

inline PGPinBindings pgPinBindings(const Database& database)
{
  PGPinBindings bindings;
  for (const auto& net : database.get_pg_net_list()) {
    const auto net_id = database.get_pg_net_name_to_idx_map().at(net.get_name());
    for (const auto& terminal : net.get_instance_pins()) {
      bindings[terminal] = net_id;
    }
  }
  return bindings;
}

inline int32_t pinNet(const PGPinBindings& bindings, const Instance& instance, const InstancePinShape& shape)
{
  const auto binding = bindings.find({instance.get_name(), shape.get_pin_name()});
  return binding == bindings.end() ? -1 : binding->second;
}

inline void indexPlacedInstanceGeometry(PGGeometryIndex& geometry, const Database& database)
{
  const auto bindings = pgPinBindings(database);
  for (const auto& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.is_delete_instance()) {
      continue;
    }
    auto add_shape = [&](const InstancePinShape& shape) { geometry.add(shape.get_layer_name(), shape, pinNet(bindings, instance, shape)); };
    const auto master = database.get_cell_master_map().find(instance.get_master_name());
    if (master == database.get_cell_master_map().end() || instance.get_macro()) {
      for (const auto& shape : instance.get_pin_shape_list()) {
        add_shape(shape);
      }
    }
    if (master != database.get_cell_master_map().end()) {
      for (const auto& shape : FPI.getPlacedShapes(instance, master->second.get_obstruction_shapes())) {
        add_shape(shape);
      }
      for (const auto& shape : FPI.getPlacedShapes(instance, master->second.get_pg_pin_shapes())) {
        add_shape(shape);
      }
    }
  }
}

// Shared by the macro and IO-core geometry indexes: a line uses the real wire
// body, a via contributes every layer shape of its stack.
inline int32_t addPGSegmentGeometry(PGGeometryIndex& geometry, const Database& database, PGSegment& segment, bool technology_rules)
{
  auto net_iter = database.get_pg_net_name_to_idx_map().find(segment.get_net_name());
  if (net_iter == database.get_pg_net_name_to_idx_map().end()) {
    return -1;
  }
  const int32_t net = net_iter->second;
  if (segment.is_line()) {
    geometry.add(segment.get_layer_name(), wireRect(segment), net);
  } else if (segment.get_type() == PGSegmentType::kVia) {
    for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
      geometry.add(shape.get_layer_name(), shape, net);
    }
  }
  return net;
}

inline PlanarRect viaFeasibleCenters(const std::string& bottom_layer, const PlanarRect& bottom_rect, const std::string& top_layer, const PlanarRect& top_rect,
                                     const PlanarRect& overlap, const std::vector<InstancePinShape>& via_shapes)
{
  PlanarRect centers = overlap;
  for (const auto& shape : via_shapes) {
    const auto& layer = shape.get_layer_name();
    if (layer == bottom_layer || layer == top_layer) {
      const PlanarRect& landing = layer == top_layer ? top_rect : bottom_rect;
      centers = {std::max(centers.get_ll_x(), landing.get_ll_x() - shape.get_ll_x()), std::max(centers.get_ll_y(), landing.get_ll_y() - shape.get_ll_y()),
                 std::min(centers.get_ur_x(), landing.get_ur_x() - shape.get_ur_x()), std::min(centers.get_ur_y(), landing.get_ur_y() - shape.get_ur_y())};
    }
  }
  return centers;
}

struct ContainedViaLanding
{
  int32_t x = 0;
  int32_t y = 0;
  int32_t width = 0;
  int32_t height = 0;
};

inline std::optional<int32_t> gridCoordinateInside(int32_t target, int32_t low, int32_t high, int32_t grid)
{
  grid = std::max(1, grid);
  const int32_t min_grid = FPUTIL.alignUp(low, grid);
  const int32_t max_grid = FPUTIL.alignDown(high, grid);
  if (min_grid > max_grid) {
    return std::nullopt;
  }
  return std::clamp(FPUTIL.alignDown(target, grid), min_grid, max_grid);
}

inline std::optional<ContainedViaLanding> fitLayerCrossingVia(const std::string& bottom_layer, const PlanarRect& bottom_rect, const std::string& top_layer,
                                                              const PlanarRect& top_rect, const PlanarRect& overlap, int32_t min_width, int32_t min_height,
                                                              int32_t grid, bool is_followpin_via = false)
{
  const int32_t overlap_width = overlap.get_width();
  const int32_t overlap_height = overlap.get_height();
  const int32_t center_x0 = (overlap.get_ll_x() + overlap.get_ur_x()) / 2;
  const int32_t center_y0 = (overlap.get_ll_y() + overlap.get_ur_y()) / 2;

  PGSegment probe;
  probe.set_bottom_layer_name(bottom_layer);
  probe.set_top_layer_name(top_layer);
  probe.set_start_coord(0, 0);
  if (is_followpin_via) {
    probe.mark_followpin_via();
  }

  struct ScoredLanding
  {
    ContainedViaLanding landing;
    int64_t shift = INT64_MAX;
    int32_t margin = INT32_MIN;
  };
  auto evaluate = [&](int32_t width, int32_t height) -> std::optional<ScoredLanding> {
    if (width <= 0 || height <= 0) {
      return std::nullopt;
    }
    probe.set_via_width(width);
    probe.set_via_height(height);
    const auto shapes = FPI.getPGViaShapes(probe);
    if (shapes.empty()) {
      return std::nullopt;
    }
    const PlanarRect centers = viaFeasibleCenters(bottom_layer, bottom_rect, top_layer, top_rect, overlap, shapes);
    if (centers.get_ll_x() > centers.get_ur_x() || centers.get_ll_y() > centers.get_ur_y()) {
      return std::nullopt;
    }
    const auto x_grid = gridCoordinateInside(center_x0, centers.get_ll_x(), centers.get_ur_x(), grid);
    const auto y_grid = gridCoordinateInside(center_y0, centers.get_ll_y(), centers.get_ur_y(), grid);
    if (!x_grid || !y_grid) {
      return std::nullopt;
    }
    const int32_t x = *x_grid;
    const int32_t y = *y_grid;
    const int64_t shift = std::abs(int64_t(x) - center_x0) + std::abs(int64_t(y) - center_y0);
    const int32_t margin = std::min({x - centers.get_ll_x(), centers.get_ur_x() - x, y - centers.get_ll_y(), centers.get_ur_y() - y});
    return ScoredLanding{{x, y, width, height}, shift, margin};
  };

  // Prefer the exact overlap footprint whenever it produces a contained via.
  if (const auto exact = evaluate(overlap_width, overlap_height)) {
    return exact->landing;
  }

  auto pick_best = [&](const std::array<std::pair<int32_t, int32_t>, 2>& candidates) -> std::optional<ContainedViaLanding> {
    std::optional<ScoredLanding> best;
    for (size_t idx = 0; idx < candidates.size(); ++idx) {
      const auto [width, height] = candidates[idx];
      if ((width == overlap_width && height == overlap_height) || (idx == 1 && candidates[1] == candidates[0])) {
        continue;
      }
      const auto scored = evaluate(width, height);
      if (!scored) {
        continue;
      }
      if (!best || scored->shift < best->shift || (scored->shift == best->shift && scored->margin > best->margin)) {
        best = scored;
      }
    }
    return best ? std::optional<ContainedViaLanding>(best->landing) : std::nullopt;
  };

  if (const auto grown = pick_best({{{std::max(overlap_width, min_width), std::max(overlap_height, min_height)},
                                     {std::max(overlap_width, min_height), std::max(overlap_height, min_width)}}})) {
    return grown;
  }
  return pick_best({{{min_width, min_height}, {min_height, min_width}}});
}

inline bool fitVia(PGSegment& via, int32_t width, int32_t height)
{
  if (width <= 0 || height <= 0) {
    return false;
  }
  const auto [min_width, min_height] = FPI.getPGViaMinSize(via.get_bottom_layer_name(), via.get_top_layer_name());
  via.set_via_width(width);
  via.set_via_height(height);
  if (!FPI.getPGViaShapes(via).empty()) {
    return true;
  }
  if (min_width == 0 || min_height == 0) {
    return !hasTechnologyViaRules();
  }
  const int32_t grown_width = std::max(width, min_width);
  const int32_t grown_height = std::max(height, min_height);
  if (grown_width == width && grown_height == height) {
    return false;
  }
  via.set_via_width(grown_width);
  via.set_via_height(grown_height);
  return !FPI.getPGViaShapes(via).empty();
}

inline bool viaFits(const std::string& bottom, const std::string& top, int32_t width, int32_t height)
{
  if (width <= 0 || height <= 0) {
    return false;
  }
  PGSegment via;
  via.set_bottom_layer_name(bottom);
  via.set_top_layer_name(top);
  return fitVia(via, width, height);
}

using PGIntervals = std::vector<std::pair<int32_t, int32_t>>;

inline void mergePGIntervals(PGIntervals& intervals)
{
  std::sort(intervals.begin(), intervals.end());
  size_t count = 0;
  for (const auto& [low, high] : intervals) {
    if (count > 0 && low <= intervals[count - 1].second) {
      intervals[count - 1].second = std::max(high, intervals[count - 1].second);
    } else {
      intervals[count++] = {low, high};
    }
  }
  intervals.resize(count);
}

inline auto firstOverlappingInterval(const PGIntervals& intervals, int32_t low)
{
  return std::upper_bound(intervals.begin(), intervals.end(), low, [](int32_t x, const auto& span) { return x < span.second; });
}

inline const std::string& rowRailNet(const PGModel& model, const Row& row, bool top)
{
  const bool flat = row.get_orient() == PlacementOrientation::kN || row.get_orient() == PlacementOrientation::kFN;
  return flat == top ? model.get_default_power_net_name() : model.get_default_ground_net_name();
}

}  // namespace ifp

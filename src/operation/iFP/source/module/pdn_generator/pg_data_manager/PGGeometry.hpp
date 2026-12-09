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

#include "Database.hpp"
#include "FPInterface.hpp"
#include "InstancePinShape.hpp"
#include "PGSegment.hpp"
#include "PlanarRect.hpp"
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

  std::set<int32_t> touching(const std::string& layer, const PlanarRect& rect) const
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
        const auto& box = obstacle.rect;
        const int32_t dx = std::min(rect.get_ur_x(), box.get_ur_x()) - std::max(rect.get_ll_x(), box.get_ll_x());
        const int32_t dy = std::min(rect.get_ur_y(), box.get_ur_y()) - std::max(rect.get_ll_y(), box.get_ll_y());
        if (dx >= 0 && dy >= 0 && (dx > 0 || dy > 0)) {
          result.insert(obstacle.net);
        }
      }
    });
    return result;
  }

  std::set<int32_t> touchingOwners(const std::string& layer, const PlanarRect& rect, int32_t net) const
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
        const auto& box = obstacle.rect;
        const int32_t dx = std::min(rect.get_ur_x(), box.get_ur_x()) - std::max(rect.get_ll_x(), box.get_ll_x());
        const int32_t dy = std::min(rect.get_ur_y(), box.get_ur_y()) - std::max(rect.get_ll_y(), box.get_ll_y());
        if (obstacle.net == net && dx >= 0 && dy >= 0 && (dx > 0 || dy > 0)) {
          result.insert(obstacle.owner);
        }
      }
    });
    return result;
  }

  bool clear(const std::string& layer, const PlanarRect& rect, int32_t net, int32_t spacing,
             const PlanarRect* shared_contact = nullptr, int32_t ignore_owner = -1) const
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
        // Only the owning macro's OBS is ignored (the pin is the landing
        // metal); its foreign-net pins still block.  owner == -1 means "no
        // owner", so it must never match the default ignore_owner == -1.
        const bool ignored_obstruction = ignore_owner >= 0 && obstacle.owner == ignore_owner && obstacle.net < 0;
        if (obstacle.net != net && !ignored_obstruction && query.get_ll_x() < box.get_ur_x() && box.get_ll_x() < query.get_ur_x()
            && query.get_ll_y() < box.get_ur_y() && box.get_ll_y() < query.get_ur_y()) {
          // Independent IO paths may meet inside their destination stripe.
          // An overlapping trunk outside that stripe is still rejected.
          if (shared_contact) {
            auto outside_contact = [&](const PlanarRect& r) {
              const int32_t lx = std::max(r.get_ll_x(), shared_contact->get_ll_x());
              const int32_t ly = std::max(r.get_ll_y(), shared_contact->get_ll_y());
              const int32_t ux = std::min(r.get_ur_x(), shared_contact->get_ur_x());
              const int32_t uy = std::min(r.get_ur_y(), shared_contact->get_ur_y());
              if (lx >= ux || ly >= uy) return std::vector<PlanarRect>{r};
              std::vector<PlanarRect> pieces;
              if (r.get_ll_x() < lx) pieces.emplace_back(r.get_ll_x(), r.get_ll_y(), lx, r.get_ur_y());
              if (ux < r.get_ur_x()) pieces.emplace_back(ux, r.get_ll_y(), r.get_ur_x(), r.get_ur_y());
              if (r.get_ll_y() < ly) pieces.emplace_back(lx, r.get_ll_y(), ux, ly);
              if (uy < r.get_ur_y()) pieces.emplace_back(lx, uy, ux, r.get_ur_y());
              return pieces;
            };
            bool separated = true;
            for (const auto& a : outside_contact(rect)) {
              for (const auto& b : outside_contact(box)) {
                if (a.get_ll_x() - spacing < b.get_ur_x() && b.get_ll_x() < a.get_ur_x() + spacing
                    && a.get_ll_y() - spacing < b.get_ur_y() && b.get_ll_y() < a.get_ur_y() + spacing) separated = false;
              }
            }
            if (separated) continue;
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

// segmentRect() expands both axes by half the wire width, which also extends
// an axis-aligned wire past its endpoints.  Clearance checks need the real
// wire body: the width applies only perpendicular to the wire.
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

// Shared by the macro and IO-core geometry indexes: a line uses the real wire
// body, a via contributes every layer shape of its stack.
inline int32_t addPGSegmentGeometry(PGGeometryIndex& geometry, const Database& database, PGSegment& segment)
{
  auto net_iter = database.get_pg_net_name_to_idx_map().find(segment.get_net_name());
  if (net_iter == database.get_pg_net_name_to_idx_map().end()) {
    return -1;
  }
  const int32_t net = net_iter->second;
  if (segment.is_line()) {
    geometry.add(segment.get_layer_name(), wireRect(segment), net);
  } else if (segment.get_type() == PGSegmentType::kVia) {
    for (const auto& shape : FPI.getPGViaShapes(segment)) {
      geometry.add(shape.get_layer_name(), shape, net);
    }
  }
  return net;
}

inline PlanarRect viaFeasibleCenters(const std::string& bottom_layer, const PlanarRect& bottom_rect, const std::string& top_layer,
                                     const PlanarRect& top_rect, const PlanarRect& overlap, const std::vector<InstancePinShape>& via_shapes)
{
  PlanarRect centers = overlap;
  for (const auto& shape : via_shapes) {
    const auto& layer = shape.get_layer_name();
    if (layer == bottom_layer || layer == top_layer) {
      const PlanarRect& landing = layer == top_layer ? top_rect : bottom_rect;
      centers = {std::max(centers.get_ll_x(), landing.get_ll_x() - shape.get_ll_x()),
                 std::max(centers.get_ll_y(), landing.get_ll_y() - shape.get_ll_y()),
                 std::min(centers.get_ur_x(), landing.get_ur_x() - shape.get_ur_x()),
                 std::min(centers.get_ur_y(), landing.get_ur_y() - shape.get_ur_y())};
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

inline std::optional<ContainedViaLanding> fitLayerCrossingVia(const std::string& bottom_layer, const PlanarRect& bottom_rect,
                                                              const std::string& top_layer, const PlanarRect& top_rect,
                                                              const PlanarRect& overlap, int32_t min_width, int32_t min_height, int32_t grid)
{
  const int32_t overlap_width = overlap.get_width();
  const int32_t overlap_height = overlap.get_height();
  const int32_t center_x0 = (overlap.get_ll_x() + overlap.get_ur_x()) / 2;
  const int32_t center_y0 = (overlap.get_ll_y() + overlap.get_ur_y()) / 2;

  auto place_coord = [&](int32_t target, int32_t low, int32_t high) {
    if (low <= target && target <= high) {
      return target;
    }
    const int32_t min_grid = FPUTIL.alignUp(low, grid);
    const int32_t max_grid = FPUTIL.alignDown(high, grid);
    if (min_grid <= max_grid) {
      return std::clamp(FPUTIL.alignDown(target, grid), min_grid, max_grid);
    }
    return std::clamp(target, low, high);
  };

  PGSegment probe;
  probe.set_bottom_layer_name(bottom_layer);
  probe.set_top_layer_name(top_layer);
  probe.set_start_coord(0, 0);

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
    const int32_t x = place_coord(center_x0, centers.get_ll_x(), centers.get_ur_x());
    const int32_t y = place_coord(center_y0, centers.get_ll_y(), centers.get_ur_y());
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
  if (min_width == 0 || min_height == 0) {
    via.set_via_width(width);
    via.set_via_height(height);
    return true;
  }
  via.set_via_width(width);
  via.set_via_height(height);
  if (!FPI.getPGViaShapes(via).empty()) {
    return true;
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

}  // namespace ifp

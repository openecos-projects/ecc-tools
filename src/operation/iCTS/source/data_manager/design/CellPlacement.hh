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
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file CellPlacement.hh
 * @brief Owned physical placement values shared by the adapter and legalization.
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "geometry/Point.hh"
#include "geometry/Rect.hh"

namespace icts {

enum class CellOrientation
{
  kN,
  kS,
  kFN,
  kFS,
  kE,
  kW,
  kFE,
  kFW
};

struct ClockCellGeometry
{
  int32_t width_dbu = 0;
  int32_t height_dbu = 0;
  Point<int> input_offset_dbu;
  Point<int> output_offset_dbu;
  std::string site_name;
  bool symmetry_x = false;
  bool symmetry_y = false;
  bool symmetry_r90 = false;
};

// The returned offsets are relative to the oriented instance origin, not to a
// pin or the unrotated cell center. This is the same LEF/DEF convention as IDB.
inline auto OrientClockCellGeometry(const ClockCellGeometry& geometry, CellOrientation orientation) -> std::optional<ClockCellGeometry>
{
  if (geometry.width_dbu <= 0 || geometry.height_dbu <= 0) {
    return std::nullopt;
  }
  bool allowed = false;
  switch (orientation) {
    case CellOrientation::kN:
      allowed = true;
      break;
    case CellOrientation::kS:
      allowed = geometry.symmetry_r90 || (geometry.symmetry_x && geometry.symmetry_y);
      break;
    case CellOrientation::kFN:
      allowed = geometry.symmetry_y || (geometry.symmetry_x && geometry.symmetry_r90);
      break;
    case CellOrientation::kFS:
      allowed = geometry.symmetry_x || (geometry.symmetry_y && geometry.symmetry_r90);
      break;
    case CellOrientation::kE:
    case CellOrientation::kW:
      allowed = geometry.symmetry_r90;
      break;
    case CellOrientation::kFE:
    case CellOrientation::kFW:
      allowed = geometry.symmetry_r90 && (geometry.symmetry_x || geometry.symmetry_y);
      break;
  }
  if (!allowed) {
    return std::nullopt;
  }
  const auto transform = [&](const Point<int>& point) -> std::optional<Point<int>> {
    const auto x = static_cast<int64_t>(point.get_x());
    const auto y = static_cast<int64_t>(point.get_y());
    const auto w = static_cast<int64_t>(geometry.width_dbu);
    const auto h = static_cast<int64_t>(geometry.height_dbu);
    int64_t ox = x;
    int64_t oy = y;
    switch (orientation) {
      case CellOrientation::kN:
        break;
      case CellOrientation::kS:
        ox = w - x;
        oy = h - y;
        break;
      case CellOrientation::kFN:
        ox = w - x;
        break;
      case CellOrientation::kFS:
        oy = h - y;
        break;
      case CellOrientation::kE:
        ox = y;
        oy = w - x;
        break;
      case CellOrientation::kW:
        ox = h - y;
        oy = x;
        break;
      case CellOrientation::kFE:
        ox = h - y;
        oy = w - x;
        break;
      case CellOrientation::kFW:
        ox = y;
        oy = x;
        break;
    }
    if (ox < std::numeric_limits<int>::min() || ox > std::numeric_limits<int>::max() || oy < std::numeric_limits<int>::min()
        || oy > std::numeric_limits<int>::max()) {
      return std::nullopt;
    }
    return Point<int>(static_cast<int>(ox), static_cast<int>(oy));
  };
  const auto input = transform(geometry.input_offset_dbu);
  const auto output = transform(geometry.output_offset_dbu);
  if (!input.has_value() || !output.has_value()) {
    return std::nullopt;
  }
  auto result = geometry;
  result.input_offset_dbu = *input;
  result.output_offset_dbu = *output;
  if (orientation == CellOrientation::kE || orientation == CellOrientation::kW || orientation == CellOrientation::kFE || orientation == CellOrientation::kFW) {
    result.width_dbu = geometry.height_dbu;
    result.height_dbu = geometry.width_dbu;
  }
  return result;
}

// Exact closed origin region for the footprint and both representative terminals.
// Coordinates must satisfy the existing nonnegative, int-representable core checks.
// This is a geometry fact, not a row/site legality or candidate-placement policy.
inline auto ClockCellOriginBounds(const ClockCellGeometry& geometry, const Rect<int>& core) -> std::optional<Rect<int>>
{
  const auto axis = [](int low, int high, int size, int input, int output) -> std::optional<std::pair<int, int>> {
    if (size <= 0) {
      return std::nullopt;
    }
    const auto min_offset = std::min<int64_t>({0, input, output});
    const auto max_offset = std::max<int64_t>({0, size, input, output});
    const auto first = std::max<int64_t>(0, low) - min_offset;
    const auto last = static_cast<int64_t>(high) - max_offset;
    if (first > last) {
      return std::nullopt;
    }
    return std::pair{static_cast<int>(first), static_cast<int>(last)};
  };
  const auto x = axis(core.get_min_x(), core.get_max_x(), geometry.width_dbu, geometry.input_offset_dbu.get_x(), geometry.output_offset_dbu.get_x());
  const auto y = axis(core.get_min_y(), core.get_max_y(), geometry.height_dbu, geometry.input_offset_dbu.get_y(), geometry.output_offset_dbu.get_y());
  if (!x.has_value() || !y.has_value()) {
    return std::nullopt;
  }
  return Rect<int>(x->first, y->first, x->second, y->second);
}

inline auto ClockCellFitsCore(const ClockCellGeometry& geometry, const Rect<int>& core, const Point<int>& origin) -> bool
{
  const auto bounds = ClockCellOriginBounds(geometry, core);
  return bounds.has_value() && bounds->contains(origin);
}

struct PlacementRow
{
  std::string name;
  std::string site_name;
  Point<int> origin;
  int count_x = 0;
  int count_y = 0;
  int pitch_x_dbu = 0;
  int pitch_y_dbu = 0;
  int site_width_dbu = 0;
  int site_height_dbu = 0;
  CellOrientation orientation = CellOrientation::kN;
};

struct PlacementBlockage
{
  Rect<int> bounds;
  bool soft = false;
  std::optional<double> max_density;
};

struct PlacementInstance
{
  std::string name;
  std::string cell_master;
  Point<int> origin;
  CellOrientation orientation = CellOrientation::kN;
  Rect<int> bounds;
  // A CTS obstacle fact, not permission for CTS to move the input instance.
  // Ordinary placed core cells are handled by the external legalizer.
  bool hard_obstacle = true;
};
struct PlacementFootprint
{
  Rect<int> bounds;
  bool hard_obstacle{};
};

struct PlacementFenceRegion
{
  std::string region_name;
  std::vector<Rect<int>> rects;
  std::vector<std::string> inst_names;
};

struct CellPlacementEnvironment
{
  Rect<int> core;
  std::vector<PlacementRow> rows;
  std::vector<PlacementInstance> placed_instances;
  std::vector<Rect<int>> reserved_rects;
  std::vector<PlacementFenceRegion> fence_regions;
  std::vector<PlacementBlockage> blockages;
  // Complete input identity namespace, including cells without a placed footprint.
  // An unplaced input has no invented obstacle but must never be claimed as new.
  std::vector<std::string> input_instance_names;
  std::vector<PlacementFootprint> footprints;

  void visitFootprints(const auto& visit) const
  {
    for (const auto& instance : placed_instances) {
      visit(instance.bounds, instance.hard_obstacle);
    }
    for (const auto& footprint : footprints) {
      visit(footprint.bounds, footprint.hard_obstacle);
    }
  }
};

inline auto RectContainedInRectUnion(const Rect<int>& query, const std::vector<Rect<int>>& union_rects) -> bool
{
  const int qx0 = query.get_min_x();
  const int qy0 = query.get_min_y();
  const int qx1 = query.get_max_x();
  const int qy1 = query.get_max_y();
  if (qx0 >= qx1 || qy0 >= qy1 || union_rects.empty()) {
    return false;
  }
  std::vector<int> ys{qy0, qy1};
  for (const auto& rect : union_rects) {
    if (rect.get_min_x() >= rect.get_max_x() || rect.get_min_y() >= rect.get_max_y()) {
      continue;
    }
    if (rect.get_max_x() <= qx0 || rect.get_min_x() >= qx1 || rect.get_max_y() <= qy0 || rect.get_min_y() >= qy1) {
      continue;
    }
    ys.push_back(std::max(qy0, rect.get_min_y()));
    ys.push_back(std::min(qy1, rect.get_max_y()));
  }
  std::sort(ys.begin(), ys.end());
  ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
  std::vector<std::pair<int, int>> xs;
  for (std::size_t index = 0U; index + 1U < ys.size(); ++index) {
    const int y0 = ys[index];
    const int y1 = ys[index + 1U];
    xs.clear();
    for (const auto& rect : union_rects) {
      if (rect.get_min_x() < rect.get_max_x() && rect.get_min_y() <= y0 && rect.get_max_y() >= y1) {
        const int rx0 = std::max(qx0, rect.get_min_x());
        const int rx1 = std::min(qx1, rect.get_max_x());
        if (rx0 < rx1) {
          xs.emplace_back(rx0, rx1);
        }
      }
    }
    if (xs.empty()) {
      return false;
    }
    std::sort(xs.begin(), xs.end());
    int covered_until = qx0;
    for (const auto& [rx0, rx1] : xs) {
      if (rx0 > covered_until) {
        return false;
      }
      covered_until = std::max(covered_until, rx1);
      if (covered_until >= qx1) {
        break;
      }
    }
    if (covered_until < qx1) {
      return false;
    }
  }
  return true;
}

}  // namespace icts

#pragma once

#include <limits>
#include <map>
#include <span>

#include "Utility.hpp"

namespace irt {

class PatchGeometry
{
 public:
  struct AreaRect
  {
    PlanarRect rect;
    PlanarRect cluster_range;
    bool is_env = false;
  };

  static bool hasMinimumAreaWitnesses(std::span<const AreaRect> rects, int64_t min_area)
  {
    if (min_area <= 0) {
      return true;
    }
    std::vector<size_t> witnesses;
    std::vector<size_t> small_rects;
    for (size_t i = 0; i < rects.size(); ++i) {
      const PlanarRect& rect = rects[i].rect;
      const int64_t area = static_cast<int64_t>(rect.getXSpan()) * rect.getYSpan();
      if (area >= min_area) {
        witnesses.push_back(i);
      } else if (area > 0) {
        small_rects.push_back(i);
      }
    }
    for (size_t i = 0; i < witnesses.size() && !small_rects.empty(); ++i) {
      const AreaRect& witness = rects[witnesses[i]];
      std::erase_if(small_rects, [&](size_t idx) {
        const AreaRect& small = rects[idx];
        if (!Utility::isClosedOverlap(witness.rect, small.rect) || !Utility::isInside(witness.cluster_range, small.cluster_range)) {
          return false;
        }
        // Boost polygon keeps point-touching rectangles in separate polygons.
        const bool positive_x_overlap = std::max(witness.rect.get_ll_x(), small.rect.get_ll_x())
                                        < std::min(witness.rect.get_ur_x(), small.rect.get_ur_x());
        const bool positive_y_overlap = std::max(witness.rect.get_ll_y(), small.rect.get_ll_y())
                                        < std::min(witness.rect.get_ur_y(), small.rect.get_ur_y());
        if (positive_x_overlap || positive_y_overlap) {
          witnesses.push_back(idx);
          return true;
        }
        return false;
      });
    }
    return std::ranges::all_of(small_rects, [&](size_t idx) { return rects[idx].is_env; });
  }

  static bool hasMinimumAreaInClusters(std::span<const AreaRect> rects, int64_t min_area)
  {
    struct ClusterGeometry
    {
      GTLPolySetInt metal;
      GTLPolySetInt env;
    };
    std::map<std::pair<int32_t, int32_t>, ClusterGeometry> clusters;
    for (const AreaRect& shape : rects) {
      if (shape.is_env) {
        continue;
      }
      const GTLRectInt rect = Utility::convertToGTLRectInt(shape.rect);
      const PlanarRect& range = shape.cluster_range;
      for (int32_t x = range.get_ll_x(); x <= range.get_ur_x(); ++x) {
        for (int32_t y = range.get_ll_y(); y <= range.get_ur_y(); ++y) {
          clusters[{x, y}].metal.insert(rect);
        }
      }
    }
    for (const AreaRect& shape : rects) {
      if (!shape.is_env) {
        continue;
      }
      const GTLRectInt rect = Utility::convertToGTLRectInt(shape.rect);
      const PlanarRect& range = shape.cluster_range;
      for (auto& [coord, cluster] : clusters) {
        const auto [x, y] = coord;
        if (range.get_ll_x() <= x && x <= range.get_ur_x() && range.get_ll_y() <= y && y <= range.get_ur_y()) {
          cluster.metal.insert(rect);
          cluster.env.insert(rect);
        }
      }
    }
    std::vector<GTLHolePolyInt> polygons;
    for (auto& entry : clusters) {
      ClusterGeometry& cluster = entry.second;
      polygons.clear();
      cluster.metal.get(polygons);
      for (const GTLHolePolyInt& polygon : polygons) {
        if (gtl::area(polygon) >= min_area) {
          continue;
        }
        if (gtl::empty(cluster.env)) {
          return false;
        }
        // Treat polygon metal fully covered by fixed shapes as environment, even if it includes result shapes.
        GTLPolySetInt delta = polygon - cluster.env;
        if (!gtl::empty(delta)) {
          return false;
        }
      }
    }
    return true;
  }

  static PlanarRect getCuttingRect(const std::vector<GTLRectInt>& rect_list, Direction direction)
  {
    if (rect_list.empty() || (direction != Direction::kHorizontal && direction != Direction::kVertical)) {
      RTLOG.error(Loc::current(), "Invalid patch cutting rectangles or direction!");
    }
    GTLRectInt best_rect = rect_list.front();
    int32_t max_span = 0;
    for (const GTLRectInt& rect : rect_list) {
      int32_t span = direction == Direction::kHorizontal ? std::abs(gtl::xl(rect) - gtl::xh(rect)) : std::abs(gtl::yl(rect) - gtl::yh(rect));
      if (max_span <= span) {
        max_span = span;
        best_rect = rect;
      }
    }
    return Utility::convertToPlanarRect(best_rect);
  }

  static int32_t getMinAreaWireLength(int32_t min_area, int64_t cutting_area, int32_t cutting_span, int32_t wire_width, int32_t manufacture_grid)
  {
    if (wire_width <= 0 || manufacture_grid <= 0 || cutting_area < 0 || cutting_span < 0) {
      RTLOG.error(Loc::current(), "Invalid minimum-area patch geometry or grid!");
    }
    const int64_t missing_area = std::max<int64_t>(0, static_cast<int64_t>(min_area) - cutting_area);
    int64_t wire_length = (missing_area + wire_width - 1) / wire_width + cutting_span;
    const int64_t remainder = wire_length % manufacture_grid;
    if (remainder != 0) {
      wire_length += manufacture_grid - remainder;
    }
    if (wire_length > std::numeric_limits<int32_t>::max()) {
      RTLOG.error(Loc::current(), "Minimum-area patch length exceeds int32_t capacity!");
    }
    return static_cast<int32_t>(wire_length);
  }

  static std::vector<int32_t> getSampleCoordList(int32_t start_coord, int32_t end_coord, int32_t manufacture_grid, int32_t sample_step, bool is_initial_sample)
  {
    if (manufacture_grid <= 0 || sample_step <= 0) {
      RTLOG.error(Loc::current(), "Invalid patch sample grid or step!");
    }
    if (end_coord < start_coord) {
      return {};
    }
    int64_t position_num = (static_cast<int64_t>(end_coord) - start_coord) / manufacture_grid + 1;
    int64_t sample_begin = is_initial_sample ? 0 : sample_step;
    int64_t sample_interval = is_initial_sample ? sample_step : 2LL * sample_step;
    std::vector<int32_t> coord_list;
    for (int64_t position_idx = sample_begin; position_idx < position_num; position_idx += sample_interval) {
      if (!is_initial_sample && position_idx == position_num - 1) {
        continue;
      }
      coord_list.push_back(static_cast<int32_t>(start_coord + position_idx * manufacture_grid));
    }
    if (is_initial_sample && (position_num - 1) % sample_step != 0) {
      coord_list.push_back(end_coord);
    }
    return coord_list;
  }

  static bool enlargeToMinArea(const GTLPolyInt& poly, int32_t min_area, int32_t manufacture_grid, const PlanarRect& die_rect, Orientation orientation,
                               PlanarRect& patch_rect)
  {
    if (manufacture_grid <= 0 || patch_rect.getXSpan() <= 0 || patch_rect.getYSpan() <= 0
        || (orientation != Orientation::kEast && orientation != Orientation::kWest && orientation != Orientation::kNorth
            && orientation != Orientation::kSouth)) {
      RTLOG.error(Loc::current(), "Invalid compact patch geometry, grid or orientation!");
    }
    int64_t poly_area = static_cast<int64_t>(gtl::area(poly));
    while (Utility::isInside(die_rect, patch_rect)) {
      int64_t patch_area = static_cast<int64_t>(patch_rect.getXSpan()) * patch_rect.getYSpan();
      int64_t overlap_area = static_cast<int64_t>(gtl::area(poly & Utility::convertToGTLRectInt(patch_rect)));
      int64_t curr_area = poly_area + patch_area - overlap_area;
      if (min_area <= curr_area) {
        return true;
      }
      int32_t cross_span = orientation == Orientation::kEast || orientation == Orientation::kWest ? patch_rect.getYSpan() : patch_rect.getXSpan();
      int64_t missing_area = min_area - curr_area;
      int64_t grow_span = (missing_area + cross_span - 1) / cross_span;
      grow_span = ((grow_span + manufacture_grid - 1) / manufacture_grid) * manufacture_grid;
      if (orientation == Orientation::kEast) {
        if (grow_span > static_cast<int64_t>(die_rect.get_ur_x()) - patch_rect.get_ur_x()) {
          return false;
        }
        patch_rect.set_ur_x(static_cast<int32_t>(patch_rect.get_ur_x() + grow_span));
      } else if (orientation == Orientation::kWest) {
        if (grow_span > static_cast<int64_t>(patch_rect.get_ll_x()) - die_rect.get_ll_x()) {
          return false;
        }
        patch_rect.set_ll_x(static_cast<int32_t>(patch_rect.get_ll_x() - grow_span));
      } else if (orientation == Orientation::kNorth) {
        if (grow_span > static_cast<int64_t>(die_rect.get_ur_y()) - patch_rect.get_ur_y()) {
          return false;
        }
        patch_rect.set_ur_y(static_cast<int32_t>(patch_rect.get_ur_y() + grow_span));
      } else {
        if (grow_span > static_cast<int64_t>(patch_rect.get_ll_y()) - die_rect.get_ll_y()) {
          return false;
        }
        patch_rect.set_ll_y(static_cast<int32_t>(patch_rect.get_ll_y() - grow_span));
      }
    }
    return false;
  }
};

}

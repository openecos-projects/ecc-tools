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
#pragma once

#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace idrc {

struct UnionRect
{
  int32_t ll_x = 0;
  int32_t ll_y = 0;
  int32_t ur_x = 0;
  int32_t ur_y = 0;
  bool is_env = false;
};

struct UnionPoint
{
  int32_t x = 0;
  int32_t y = 0;

  bool operator==(const UnionPoint&) const = default;
};

// Union of the overlapping rectangles of one routing net.
//
// Each connected group is painted on a grid of its own coordinates, one bit per cell. Polygons, vertices and maximum
// rectangles come out in the order of Boost.Polygon, because rules break ties by position in the pools. Groups with
// holes, corner contacts or a very large grid are refused and the caller uses Boost for the net.
class RectUnion
{
 public:
  struct Polygon
  {
    int32_t point_begin = 0;
    int32_t point_count = 0;
    int32_t max_rect_begin = 0;
    int32_t max_rect_count = 0;
    int32_t min_span = 0;  // shortest horizontal or vertical run inside the polygon
    bool is_env = false;  // no part of the polygon comes from result shapes only
  };

  // Every rectangle must have an open area. Returns false when the net has to go through Boost.
  bool build(std::span<const UnionRect> rects, bool need_max_rects, bool need_env_max_rects);

  std::span<const Polygon> get_polygons() const { return _polygons; }
  std::span<const UnionPoint> get_points(const Polygon& polygon) const
  {
    return std::span(_points).subspan(polygon.point_begin, polygon.point_count);
  }
  std::span<const UnionRect> get_max_rects(const Polygon& polygon) const
  {
    return std::span(_max_rects).subspan(polygon.max_rect_begin, polygon.max_rect_count);
  }
  // Whether an environment shape touches a result shape.
  bool has_mixed_group() const { return _has_mixed_group; }
  // Maximum rectangles of the environment shapes alone.
  std::span<const UnionRect> get_env_max_rects() const { return _env_max_rects; }

 private:
  static constexpr int32_t kMaxGridWords = 1 << 16;
  static constexpr int32_t kMaxGroupRects = 4096;

  // Rows of cells, with an empty row below and above.
  using Grid = std::vector<uint64_t>;

  struct Slice
  {
    int32_t begin = 0;  // columns [begin, end)
    int32_t end = 0;
    int32_t bottom = 0;  // rows [bottom, top)
    int32_t top = 0;
    int32_t child_begin = 0;
    int32_t child_count = 0;
    int32_t last_trace = -1;
  };
  struct Trace
  {
    int32_t begin = 0;
    int32_t end = 0;
    int32_t previous = -1;  // earlier trace of the same slice
  };

  void group(std::span<const UnionRect> rects);
  bool buildGroup(std::span<const UnionRect> rects, bool need_max_rects, bool need_env_max_rects);
  const uint64_t* rowOf(const Grid& grid, int32_t row) const { return grid.data() + static_cast<size_t>(row + 1) * _word_num; }
  uint64_t* rowOf(Grid& grid, int32_t row) const { return grid.data() + static_cast<size_t>(row + 1) * _word_num; }
  bool countCorners(const Grid& grid, int32_t& corner_count) const;
  int32_t measureMinSpan();
  bool traceOutline(const Grid& grid, int32_t corner_count);
  void coverGrid(const Grid& grid, std::vector<UnionRect>& out, std::vector<std::pair<int32_t, int32_t>>* keys);
  void coverSlice(int32_t slice_idx, int32_t begin, int32_t end, int32_t bottom, std::vector<UnionRect>& out);
  bool addTrace(Slice& slice, int32_t begin, int32_t end);
  void sortEnvMaxRects();

  int32_t _row_num = 0;
  int32_t _word_num = 0;
  bool _has_mixed_group = false;
  std::vector<int32_t> _xs;
  std::vector<int32_t> _ys;
  Grid _cells;
  Grid _env_cells;
  std::vector<int32_t> _run_starts;
  std::vector<Slice> _slices;
  std::vector<Slice> _open_slices;
  std::vector<Slice> _next_slices;
  std::vector<std::pair<int32_t, int32_t>> _slice_starts;
  std::vector<int32_t> _children;
  std::vector<Trace> _traces;
  std::vector<int32_t> _parents;
  std::vector<std::pair<int32_t, int32_t>> _order;
  std::vector<UnionRect> _group_rects;
  std::vector<int32_t> _group_ids;
  std::vector<int32_t> _group_ends;

  std::vector<Polygon> _polygons;
  std::vector<UnionPoint> _points;
  std::vector<UnionRect> _max_rects;
  std::vector<UnionRect> _env_max_rects;
  std::vector<std::pair<int32_t, int32_t>> _env_keys;
};

}  // namespace idrc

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
#include "RectUnion.hpp"

#include <algorithm>
#include <bit>
#include <iterator>
#include <numeric>
#include <utility>

namespace idrc {

namespace {

bool isClosedOverlap(const UnionRect& a, const UnionRect& b)
{
  return a.ll_x <= b.ur_x && b.ll_x <= a.ur_x && a.ll_y <= b.ur_y && b.ll_y <= a.ur_y;
}

constexpr int32_t kWordBits = 64;

// Calls visit(word, mask) for the words that hold columns [begin, end).
template <typename Fn>
void forEachWord(int32_t begin, int32_t end, Fn visit)
{
  const int32_t last = (end - 1) / kWordBits;
  for (int32_t word = begin / kWordBits; word <= last; ++word) {
    uint64_t mask = ~uint64_t{0};
    if (word == begin / kWordBits) {
      mask &= ~uint64_t{0} << (begin % kWordBits);
    }
    if (word == last) {
      mask &= ~uint64_t{0} >> (kWordBits - 1 - (end - 1) % kWordBits);
    }
    visit(word, mask);
  }
}

// First column at or after `column` whose cell equals `covered`, or the end of the row.
int32_t findColumn(const uint64_t* row, int32_t word_num, int32_t column, bool covered)
{
  const uint64_t flip = covered ? 0 : ~uint64_t{0};
  int32_t word = column / kWordBits;
  if (word >= word_num) {
    return word_num * kWordBits;
  }
  uint64_t bits = (row[word] ^ flip) & (~uint64_t{0} << (column % kWordBits));
  while (!bits) {
    if (++word == word_num) {
      return word_num * kWordBits;
    }
    bits = row[word] ^ flip;
  }
  return word * kWordBits + std::countr_zero(bits);
}

void sortUnique(std::vector<int32_t>& values)
{
  std::ranges::sort(values);
  values.erase(std::unique(values.begin(), values.end()), values.end());
}

int32_t indexOf(const std::vector<int32_t>& values, int32_t value)
{
  return static_cast<int32_t>(std::ranges::lower_bound(values, value) - values.begin());
}

}  // namespace

bool RectUnion::build(std::span<const UnionRect> rects, bool need_max_rects, bool need_env_max_rects)
{
  _polygons.clear();
  _points.clear();
  _max_rects.clear();
  _env_max_rects.clear();
  _env_keys.clear();
  _has_mixed_group = false;

  group(rects);
  int32_t begin = 0;
  for (const int32_t end : _group_ends) {
    if (!buildGroup(std::span(_group_rects).subspan(begin, end - begin), need_max_rects, need_env_max_rects)) {
      return false;
    }
    begin = end;
  }
  if (_polygons.size() > 1) {
    // Boost closes polygons from bottom to top, then from left to right.
    const auto key = [&](const Polygon& polygon) {
      const UnionPoint& top_right = _points[polygon.point_begin + polygon.point_count - 2];
      return std::pair{top_right.y, top_right.x};
    };
    std::ranges::sort(_polygons, {}, key);
    sortEnvMaxRects();
  }
  return true;
}

void RectUnion::group(std::span<const UnionRect> rects)
{
  const int32_t rect_num = static_cast<int32_t>(rects.size());
  _parents.resize(rect_num);
  std::iota(_parents.begin(), _parents.end(), 0);
  const auto find = [&](int32_t idx) {
    while (_parents[idx] != idx) {
      _parents[idx] = _parents[_parents[idx]];
      idx = _parents[idx];
    }
    return idx;
  };
  const auto unite = [&](int32_t a, int32_t b) {
    a = find(a);
    b = find(b);
    if (a != b) {
      _parents[std::max(a, b)] = std::min(a, b);
    }
  };

  if (rect_num <= 16) {
    for (int32_t i = 1; i < rect_num; ++i) {
      for (int32_t j = 0; j < i; ++j) {
        if (isClosedOverlap(rects[i], rects[j])) {
          unite(i, j);
        }
      }
    }
  } else {
    _order.clear();
    for (int32_t i = 0; i < rect_num; ++i) {
      _order.emplace_back(rects[i].ll_x, i);
    }
    std::ranges::sort(_order);
    for (int32_t i = 0; i < rect_num; ++i) {
      const UnionRect& rect = rects[_order[i].second];
      for (int32_t j = i + 1; j < rect_num && _order[j].first <= rect.ur_x; ++j) {
        if (isClosedOverlap(rect, rects[_order[j].second])) {
          unite(_order[i].second, _order[j].second);
        }
      }
    }
  }

  // A root is the first rectangle of its group. Keep groups in that order and rectangles in input order.
  _group_ends.clear();
  _group_ids.resize(rect_num);
  for (int32_t i = 0; i < rect_num; ++i) {
    const int32_t root = find(i);
    if (root == i) {
      _group_ids[i] = static_cast<int32_t>(_group_ends.size());
      _group_ends.push_back(0);
    } else {
      _group_ids[i] = _group_ids[root];
    }
    ++_group_ends[_group_ids[i]];
  }
  int32_t offset = 0;
  for (int32_t& end : _group_ends) {
    offset += std::exchange(end, offset);
  }
  _group_rects.resize(rect_num);
  for (int32_t i = 0; i < rect_num; ++i) {
    _group_rects[_group_ends[_group_ids[i]]++] = rects[i];
  }
}

bool RectUnion::buildGroup(std::span<const UnionRect> rects, bool need_max_rects, bool need_env_max_rects)
{
  if (rects.size() > kMaxGroupRects) {
    return false;  // bounds the depth of coverSlice()
  }
  Polygon polygon;
  polygon.point_begin = static_cast<int32_t>(_points.size());
  polygon.max_rect_begin = static_cast<int32_t>(_max_rects.size());

  UnionRect bounds = rects.front();
  int32_t env_num = 0;
  for (const UnionRect& rect : rects) {
    bounds.ll_x = std::min(bounds.ll_x, rect.ll_x);
    bounds.ll_y = std::min(bounds.ll_y, rect.ll_y);
    bounds.ur_x = std::max(bounds.ur_x, rect.ur_x);
    bounds.ur_y = std::max(bounds.ur_y, rect.ur_y);
    env_num += rect.is_env;
  }
  const bool any_env = env_num > 0;
  const bool all_env = env_num == static_cast<int32_t>(rects.size());
  _has_mixed_group |= any_env && !all_env;

  // One rectangle often covers the others, such as a wire over its via pads.
  const auto covers = [&](const UnionRect& rect) {
    return rect.ll_x == bounds.ll_x && rect.ll_y == bounds.ll_y && rect.ur_x == bounds.ur_x && rect.ur_y == bounds.ur_y;
  };
  const bool env_covers = any_env && std::ranges::any_of(rects, [&](const UnionRect& rect) { return rect.is_env && covers(rect); });
  if (env_covers || (env_num <= 1 && std::ranges::any_of(rects, covers))) {
    bounds.is_env = env_covers;
    _points.push_back({bounds.ll_x, bounds.ll_y});
    _points.push_back({bounds.ur_x, bounds.ll_y});
    _points.push_back({bounds.ur_x, bounds.ur_y});
    _points.push_back({bounds.ll_x, bounds.ur_y});
    polygon.point_count = 4;
    polygon.is_env = env_covers;
    polygon.min_span = std::min(bounds.ur_x - bounds.ll_x, bounds.ur_y - bounds.ll_y);
    if (need_max_rects) {
      _max_rects.push_back(bounds);
      polygon.max_rect_count = 1;
    }
    if (need_env_max_rects && any_env) {
      const UnionRect& env_rect = env_covers ? bounds : *std::ranges::find(rects, true, &UnionRect::is_env);
      _env_max_rects.push_back(env_rect);
      _env_keys.emplace_back(env_rect.ur_y, env_rect.ll_x);
    }
    _polygons.push_back(polygon);
    return true;
  }

  _xs.clear();
  _ys.clear();
  for (const UnionRect& rect : rects) {
    _xs.push_back(rect.ll_x);
    _xs.push_back(rect.ur_x);
    _ys.push_back(rect.ll_y);
    _ys.push_back(rect.ur_y);
  }
  sortUnique(_xs);
  sortUnique(_ys);
  // One spare column keeps every grid line inside the row.
  _row_num = static_cast<int32_t>(_ys.size()) - 1;
  _word_num = static_cast<int32_t>(_xs.size() + kWordBits - 1) / kWordBits;
  const int64_t grid_words = static_cast<int64_t>(_row_num + 2) * _word_num;
  if (grid_words > kMaxGridWords) {
    return false;
  }
  _cells.assign(grid_words, 0);
  _env_cells.assign(grid_words, 0);
  for (const UnionRect& rect : rects) {
    const int32_t begin = indexOf(_xs, rect.ll_x);
    const int32_t end = indexOf(_xs, rect.ur_x);
    const int32_t top = indexOf(_ys, rect.ur_y);
    for (int32_t row = indexOf(_ys, rect.ll_y); row < top; ++row) {
      uint64_t* cells = rowOf(_cells, row);
      uint64_t* env_cells = rowOf(_env_cells, row);
      forEachWord(begin, end, [&](int32_t word, uint64_t mask) {
        cells[word] |= mask;
        env_cells[word] |= rect.is_env ? mask : 0;
      });
    }
  }

  int32_t corner_count = 0;
  if (!countCorners(_cells, corner_count) || !traceOutline(_cells, corner_count)) {
    return false;
  }
  polygon.point_count = static_cast<int32_t>(_points.size()) - polygon.point_begin;
  polygon.is_env = _cells == _env_cells;
  polygon.min_span = measureMinSpan();

  if (need_max_rects) {
    // coverGrid() leaves grid indexes in the rectangles.
    coverGrid(_cells, _max_rects, nullptr);
    for (size_t i = polygon.max_rect_begin; i < _max_rects.size(); ++i) {
      UnionRect& rect = _max_rects[i];
      rect.is_env = any_env;
      for (int32_t row = rect.ll_y; row < rect.ur_y && rect.is_env; ++row) {
        rect.is_env = findColumn(rowOf(_env_cells, row), _word_num, rect.ll_x, false) >= rect.ur_x;
      }
      rect.ll_x = _xs[rect.ll_x];
      rect.ur_x = _xs[rect.ur_x];
      rect.ll_y = _ys[rect.ll_y];
      rect.ur_y = _ys[rect.ur_y];
    }
    polygon.max_rect_count = static_cast<int32_t>(_max_rects.size()) - polygon.max_rect_begin;
  }
  if (need_env_max_rects && any_env) {
    if (!countCorners(_env_cells, corner_count)) {
      return false;
    }
    const size_t begin = _env_max_rects.size();
    coverGrid(_env_cells, _env_max_rects, &_env_keys);
    for (size_t i = begin; i < _env_max_rects.size(); ++i) {
      UnionRect& rect = _env_max_rects[i];
      rect = {_xs[rect.ll_x], _ys[rect.ll_y], _xs[rect.ur_x], _ys[rect.ur_y], true};
    }
  }
  _polygons.push_back(polygon);
  return true;
}

// A grid point is a corner when an odd number of the four cells around it is covered. Returns false when two cells touch
// at the point only.
bool RectUnion::countCorners(const Grid& grid, int32_t& corner_count) const
{
  corner_count = 0;
  for (int32_t line = 0; line <= _row_num; ++line) {
    const uint64_t* below = rowOf(grid, line - 1);
    const uint64_t* above = rowOf(grid, line);
    uint64_t below_carry = 0;
    uint64_t above_carry = 0;
    for (int32_t word = 0; word < _word_num; ++word) {
      const uint64_t below_right = below[word];
      const uint64_t above_right = above[word];
      const uint64_t below_left = (below_right << 1) | below_carry;
      const uint64_t above_left = (above_right << 1) | above_carry;
      below_carry = below_right >> (kWordBits - 1);
      above_carry = above_right >> (kWordBits - 1);
      if ((below_left & above_right & ~below_right & ~above_left) | (below_right & above_left & ~below_left & ~above_right)) {
        return false;
      }
      corner_count += std::popcount(below_left ^ below_right ^ above_left ^ above_right);
    }
  }
  return true;
}

int32_t RectUnion::measureMinSpan()
{
  int32_t min_span = _xs.back() - _xs.front();
  _run_starts.resize(static_cast<size_t>(_word_num) * kWordBits);
  for (int32_t line = 0; line <= _row_num; ++line) {
    const uint64_t* below = rowOf(_cells, line - 1);
    const uint64_t* above = rowOf(_cells, line);
    int32_t run_begin = 0;
    uint64_t carry = 0;
    for (int32_t word = 0; word < _word_num; ++word) {
      for (uint64_t changed = below[word] ^ above[word]; changed; changed &= changed - 1) {
        const int32_t column = word * kWordBits + std::countr_zero(changed);
        if ((above[word] >> (column % kWordBits)) & 1) {
          _run_starts[column] = _ys[line];
        } else {
          min_span = std::min(min_span, _ys[line] - _run_starts[column]);
        }
      }
      for (uint64_t edges = above[word] ^ ((above[word] << 1) | carry); edges; edges &= edges - 1) {
        const int32_t column = word * kWordBits + std::countr_zero(edges);
        if ((above[word] >> (column % kWordBits)) & 1) {
          run_begin = _xs[column];
        } else {
          min_span = std::min(min_span, _xs[column] - run_begin);
        }
      }
      carry = above[word] >> (kWordBits - 1);
    }
  }
  return min_span;
}

// Walks the outer boundary counterclockwise. Boost ends the vertex list with the top edge that reaches furthest right.
bool RectUnion::traceOutline(const Grid& grid, int32_t corner_count)
{
  const auto covered = [&](int32_t column, int32_t row) {
    return column >= 0 && ((rowOf(grid, row)[column / kWordBits] >> (column % kWordBits)) & 1);
  };
  const size_t begin = _points.size();
  int32_t start_x = static_cast<int32_t>(_xs.size()) - 1;
  while (!covered(start_x - 1, _row_num - 1)) {
    --start_x;
  }
  const int32_t start_y = _row_num;
  int32_t x = start_x;
  int32_t y = start_y;
  // Directions: 0 east, 1 north, 2 west, 3 south. Metal stays on the left.
  int32_t direction = 2;
  do {
    int32_t turn = 0;
    do {
      x += direction == 0 ? 1 : (direction == 2 ? -1 : 0);
      y += direction == 1 ? 1 : (direction == 3 ? -1 : 0);
      bool left = false;
      bool right = false;
      switch (direction) {
        case 0:
          left = covered(x, y);
          right = covered(x, y - 1);
          break;
        case 1:
          left = covered(x - 1, y);
          right = covered(x, y);
          break;
        case 2:
          left = covered(x - 1, y - 1);
          right = covered(x - 1, y);
          break;
        default:
          left = covered(x, y - 1);
          right = covered(x - 1, y - 1);
          break;
      }
      turn = right ? 3 : (left ? 0 : 1);
    } while (turn == 0);
    direction = (direction + turn) & 3;
    _points.push_back({_xs[x], _ys[y]});
  } while (x != start_x || y != start_y);
  if (static_cast<int32_t>(_points.size() - begin) != corner_count) {
    return false;  // the remaining corners belong to holes
  }
  // The walk recorded the end of the top edge first and its start last.
  std::rotate(_points.begin() + begin, _points.begin() + begin + 1, _points.end());
  return true;
}

// Same traversal as boost::polygon::MaxCover, which fixes the order of the rectangles.
void RectUnion::coverGrid(const Grid& grid, std::vector<UnionRect>& out, std::vector<std::pair<int32_t, int32_t>>* keys)
{
  // Cut the area into horizontal slices, sorted by top row and then by column.
  _slices.clear();
  _open_slices.clear();
  for (int32_t row = 0; row <= _row_num; ++row) {
    const uint64_t* current = rowOf(grid, row);
    if (std::equal(current, current + _word_num, rowOf(grid, row - 1))) {
      continue;
    }
    _next_slices.clear();
    size_t open_idx = 0;
    const auto close_slice = [&] {
      _slices.push_back(_open_slices[open_idx++]);
      _slices.back().top = row;
    };
    const int32_t column_end = _word_num * kWordBits;
    for (int32_t begin = findColumn(current, _word_num, 0, true); begin < column_end;) {
      const int32_t end = findColumn(current, _word_num, begin, false);
      while (open_idx < _open_slices.size() && _open_slices[open_idx].begin < begin) {
        close_slice();
      }
      if (open_idx < _open_slices.size() && _open_slices[open_idx].begin == begin && _open_slices[open_idx].end == end) {
        _next_slices.push_back(_open_slices[open_idx++]);
      } else {
        _next_slices.push_back({.begin = begin, .end = end, .bottom = row});
      }
      begin = findColumn(current, _word_num, end, true);
    }
    while (open_idx < _open_slices.size()) {
      close_slice();
    }
    std::swap(_open_slices, _next_slices);
  }

  // The children of a slice start on its top edge.
  const int32_t slice_num = static_cast<int32_t>(_slices.size());
  _children.clear();
  _slice_starts.clear();
  for (int32_t i = 0; i < slice_num; ++i) {
    _slice_starts.emplace_back(_slices[i].bottom, i);
  }
  const auto start_key = [&](const std::pair<int32_t, int32_t>& start) { return std::pair{start.first, _slices[start.second].begin}; };
  std::ranges::sort(_slice_starts, {}, start_key);
  for (Slice& slice : _slices) {
    slice.child_begin = static_cast<int32_t>(_children.size());
    auto start = std::ranges::lower_bound(_slice_starts, std::pair{slice.top, slice.begin}, {}, start_key);
    if (start != _slice_starts.begin() && std::prev(start)->first == slice.top && _slices[std::prev(start)->second].end > slice.begin) {
      --start;
    }
    for (; start != _slice_starts.end() && start->first == slice.top && _slices[start->second].begin < slice.end; ++start) {
      _children.push_back(start->second);
    }
    slice.child_count = static_cast<int32_t>(_children.size()) - slice.child_begin;
  }

  _traces.clear();
  for (int32_t i = 0; i < slice_num; ++i) {
    Slice& slice = _slices[i];
    const size_t out_begin = out.size();
    if (addTrace(slice, slice.begin, slice.end)) {
      bool is_maximal = true;
      for (const int32_t child : std::span(_children).subspan(slice.child_begin, slice.child_count)) {
        coverSlice(child, slice.begin, slice.end, slice.bottom, out);
        is_maximal &= _slices[child].begin > slice.begin || _slices[child].end < slice.end;
      }
      if (is_maximal) {
        out.push_back({slice.begin, slice.bottom, slice.end, slice.top, false});
      }
    }
    if (keys) {
      keys->insert(keys->end(), out.size() - out_begin, {_ys[slice.top], _xs[slice.begin]});
    }
  }
}

void RectUnion::coverSlice(int32_t slice_idx, int32_t begin, int32_t end, int32_t bottom, std::vector<UnionRect>& out)
{
  Slice& slice = _slices[slice_idx];
  begin = std::max(begin, slice.begin);
  end = std::min(end, slice.end);
  if (begin >= end || !addTrace(slice, begin, end)) {
    return;
  }
  const auto children = std::span(_children).subspan(slice.child_begin, slice.child_count);
  if (std::ranges::none_of(children, [&](int32_t child) { return _slices[child].begin <= begin && end <= _slices[child].end; })) {
    out.push_back({begin, bottom, end, slice.top, false});
  }
  for (const int32_t child : children) {
    coverSlice(child, begin, end, bottom, out);
  }
}

bool RectUnion::addTrace(Slice& slice, int32_t begin, int32_t end)
{
  for (int32_t idx = slice.last_trace; idx >= 0; idx = _traces[idx].previous) {
    if (_traces[idx].begin == begin && _traces[idx].end == end) {
      return false;
    }
  }
  _traces.push_back({begin, end, slice.last_trace});
  slice.last_trace = static_cast<int32_t>(_traces.size()) - 1;
  return true;
}

void RectUnion::sortEnvMaxRects()
{
  // Boost covers all environment shapes in one pass, ordered by the slice that starts each rectangle.
  if (std::ranges::is_sorted(_env_keys)) {
    return;
  }
  std::vector<int32_t> order(_env_keys.size());
  std::iota(order.begin(), order.end(), 0);
  std::ranges::stable_sort(order, {}, [&](int32_t idx) { return _env_keys[idx]; });
  std::vector<UnionRect> sorted;
  sorted.reserve(order.size());
  for (const int32_t idx : order) {
    sorted.push_back(_env_max_rects[idx]);
  }
  _env_max_rects = std::move(sorted);
}

}  // namespace idrc

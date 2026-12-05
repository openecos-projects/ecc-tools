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

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <vector>

namespace ids {

template <typename Rect>
void extendRegionBounds(Rect& bounds, const Rect& rect)
{
  bounds.set_ll(std::min(bounds.get_ll_x(), rect.get_ll_x()), std::min(bounds.get_ll_y(), rect.get_ll_y()));
  bounds.set_ur(std::max(bounds.get_ur_x(), rect.get_ur_x()), std::max(bounds.get_ur_y(), rect.get_ur_y()));
}

template <typename Rect>
class RuleRegionFilter
{
 public:
  explicit RuleRegionFilter(size_t region_count) { _regions.reserve(region_count); }

  void add(const Rect& searched_rect, int32_t routing_layer, std::span<const int32_t> cut_layers)
  {
    _index_built = false;
    auto& region = _regions.emplace_back(searched_rect, routing_layer, cut_layers);
    for (int64_t layer = int64_t{routing_layer} - 1; layer <= int64_t{routing_layer} + 1; ++layer) {
      const uint64_t bit = layerBit(layer);
      region.routing_mask |= bit;
      _has_unmasked_routing |= bit == 0;
    }
    for (int32_t layer : cut_layers) {
      const uint64_t bit = layerBit(layer);
      region.cut_mask |= bit;
      _has_unmasked_cut |= bit == 0;
    }
    _all_routing_mask |= region.routing_mask;
    _all_cut_mask |= region.cut_mask;
    extendRegionBounds(_bounds, searched_rect);
  }

  // Finalize after adding regions and before sharing the filter with readers.
  void buildIndex()
  {
    _index_built = false;
    _global_regions.clear();
    _cell_offsets.clear();
    _cell_regions.clear();
    if (_regions.size() <= 32) {
      return;
    }

    const int64_t width = int64_t{_bounds.get_ur_x()} - _bounds.get_ll_x();
    const int64_t height = int64_t{_bounds.get_ur_y()} - _bounds.get_ll_y();
    const size_t target = std::clamp<size_t>(static_cast<size_t>(std::sqrt(static_cast<double>(_regions.size()))), 8, 128);
    _nx = width > 0 ? target : 1;
    _ny = height > 0 ? target : 1;
    const auto nx = static_cast<int64_t>(_nx);
    const auto ny = static_cast<int64_t>(_ny);
    _step_x = width > 0 ? (width + nx - 1) / nx : 1;
    _step_y = height > 0 ? (height + ny - 1) / ny : 1;

    const size_t cell_count = _nx * _ny;
    const size_t global_threshold = cell_count / 4;
    const auto visit_cells = [&](const CellRange& range, const auto& visit) {
      for (size_t cy = range.y0; cy <= range.y1; ++cy) {
        for (size_t cx = range.x0; cx <= range.x1; ++cx) {
          visit(cy * _nx + cx);
        }
      }
    };
    _cell_offsets.resize(cell_count + 1);
    for (size_t idx = 0; idx < _regions.size(); ++idx) {
      const auto range = cellRange(_regions[idx].searched_rect);
      if (range.cellCount() > global_threshold) {
        _global_regions.push_back(idx);
      } else {
        visit_cells(range, [&](size_t cell) { ++_cell_offsets[cell + 1]; });
      }
    }
    std::partial_sum(_cell_offsets.begin(), _cell_offsets.end(), _cell_offsets.begin());
    _cell_regions.resize(_cell_offsets.back());
    auto next = _cell_offsets;
    for (size_t idx = 0; idx < _regions.size(); ++idx) {
      const auto range = cellRange(_regions[idx].searched_rect);
      if (range.cellCount() <= global_threshold) {
        visit_cells(range, [&](size_t cell) { _cell_regions[next[cell]++] = idx; });
      }
    }
    _index_built = true;
  }

  template <typename Overlaps>
  bool matches(const Rect& rect, bool is_routing, int32_t layer, Overlaps overlaps) const
  {
    if (_regions.empty() || !overlaps(_bounds, rect)) {
      return false;
    }
    const uint64_t bit = layerBit(layer);
    if (bit != 0) {
      if (((is_routing ? _all_routing_mask : _all_cut_mask) & bit) == 0) {
        return false;
      }
    } else if (!(is_routing ? _has_unmasked_routing : _has_unmasked_cut)) {
      return false;
    }

    const auto matches_region
        = [&](const RegionFilter& region) { return region.matchesLayer(is_routing, layer, bit) && overlaps(region.searched_rect, rect); };
    if (!_index_built) {
      return std::ranges::any_of(_regions, matches_region);
    }
    for (size_t idx : _global_regions) {
      if (matches_region(_regions[idx])) {
        return true;
      }
    }
    const auto range = cellRange(rect);
    for (size_t cy = range.y0; cy <= range.y1; ++cy) {
      for (size_t cx = range.x0; cx <= range.x1; ++cx) {
        const size_t cell = cy * _nx + cx;
        for (size_t pos = _cell_offsets[cell]; pos < _cell_offsets[cell + 1]; ++pos) {
          if (matches_region(_regions[_cell_regions[pos]])) {
            return true;
          }
        }
      }
    }
    return false;
  }

  const Rect& bounds() const { return _bounds; }

 private:
  static uint64_t layerBit(int64_t layer) { return 0 <= layer && layer < 64 ? uint64_t{1} << layer : 0; }

  struct RegionFilter
  {
    Rect searched_rect;
    int32_t routing_layer;
    std::span<const int32_t> cut_layers;
    uint64_t routing_mask = 0;
    uint64_t cut_mask = 0;

    bool matchesLayer(bool is_routing, int32_t layer, uint64_t bit) const
    {
      if (bit != 0) {
        return ((is_routing ? routing_mask : cut_mask) & bit) != 0;
      }
      if (is_routing) {
        return int64_t{routing_layer} - 1 <= layer && layer <= int64_t{routing_layer} + 1;
      }
      return std::ranges::find(cut_layers, layer) != cut_layers.end();
    }
  };

  struct CellRange
  {
    size_t x0;
    size_t x1;
    size_t y0;
    size_t y1;

    size_t cellCount() const { return (x1 - x0 + 1) * (y1 - y0 + 1); }
  };

  size_t cellX(int32_t x) const
  {
    if (_nx == 1) {
      return 0;
    }
    const int32_t clamped = std::clamp(x, _bounds.get_ll_x(), _bounds.get_ur_x());
    return std::min(_nx - 1, static_cast<size_t>((int64_t{clamped} - _bounds.get_ll_x()) / _step_x));
  }

  size_t cellY(int32_t y) const
  {
    if (_ny == 1) {
      return 0;
    }
    const int32_t clamped = std::clamp(y, _bounds.get_ll_y(), _bounds.get_ur_y());
    return std::min(_ny - 1, static_cast<size_t>((int64_t{clamped} - _bounds.get_ll_y()) / _step_y));
  }

  CellRange cellRange(const Rect& rect) const
  {
    // Include both endpoint cells so rectangles touching a cell boundary can match.
    const auto [x0, x1] = std::minmax({cellX(rect.get_ll_x()), cellX(rect.get_ur_x())});
    const auto [y0, y1] = std::minmax({cellY(rect.get_ll_y()), cellY(rect.get_ur_y())});
    return {x0, x1, y0, y1};
  }

  std::vector<RegionFilter> _regions;
  Rect _bounds{std::numeric_limits<int32_t>::max(), std::numeric_limits<int32_t>::max(), std::numeric_limits<int32_t>::min(),
               std::numeric_limits<int32_t>::min()};
  uint64_t _all_routing_mask = 0;
  uint64_t _all_cut_mask = 0;
  bool _has_unmasked_routing = false;
  bool _has_unmasked_cut = false;

  bool _index_built = false;
  size_t _nx = 1;
  size_t _ny = 1;
  int64_t _step_x = 1;
  int64_t _step_y = 1;
  std::vector<size_t> _global_regions;
  std::vector<size_t> _cell_offsets;
  std::vector<size_t> _cell_regions;
};

}

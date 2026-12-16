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
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "AccessPoint.hpp"
#include "GridMap.hpp"

#include "PABox.hpp"
#include "PAComParam.hpp"
#include "PAIterParam.hpp"
#include "PANet.hpp"
#include "RTHeader.hpp"
#include "Utility.hpp"

namespace irt {

class PAEnvironmentGrid
{
 public:
  void init(int32_t x_size, int32_t y_size)
  {
    clear();
    _grid.init(x_size, y_size);
  }
  void build(GridMap<PABox>& boxes);
  void update(PABox* box, const std::optional<PlanarRect>& old_rect, const std::optional<PlanarRect>& new_rect);
  void clear();

  template <typename Callback>
  void forEachAt(const PlanarCoord& box_index, Callback&& fn) const
  {
    if (!_grid.isInside(box_index.get_x(), box_index.get_y())) {
      return;
    }
    for (PABox* box : _grid[box_index.get_x()][box_index.get_y()]) {
      fn(box);
    }
    for (const auto& [rect, box] : _large_entries) {
      if (RTUTIL.isInside(rect, box_index)) {
        fn(box);
      }
    }
  }

 private:
  static bool isLarge(const PlanarRect& rect)
  {
    constexpr int64_t max_cells_per_box = 64;
    const int64_t width = int64_t(rect.get_ur_x()) - rect.get_ll_x() + 1;
    const int64_t height = int64_t(rect.get_ur_y()) - rect.get_ll_y() + 1;
    return width > max_cells_per_box || height > max_cells_per_box || width * height > max_cells_per_box;
  }

  GridMap<std::vector<PABox*>> _grid;
  std::vector<std::pair<PlanarRect, PABox*>> _large_entries;
};

class PAAccessPointGrid
{
 public:
  struct Entry
  {
    int32_t net_idx;
    AccessPoint* point;

    bool operator==(const Entry&) const = default;
  };

  // Build spatial index in two passes: count points, then scatter.
  template <typename CountPoints, typename ScatterPoints>
  void build(const PlanarRect& die, int32_t gcell_x_size, int32_t gcell_y_size, CountPoints count_points, ScatterPoints scatter_points)
  {
    clear();
    _origin_x = die.get_ll_x();
    _origin_y = die.get_ll_y();
    _tile_x_count = std::max<int64_t>(1, (int64_t(gcell_x_size) + 3) / 4);
    _tile_y_count = std::max<int64_t>(1, (int64_t(gcell_y_size) + 3) / 4);
    _tile_width = (std::max<int64_t>(1, int64_t(die.get_ur_x()) - _origin_x + 1) + _tile_x_count - 1) / _tile_x_count;
    _tile_height = (std::max<int64_t>(1, int64_t(die.get_ur_y()) - _origin_y + 1) + _tile_y_count - 1) / _tile_y_count;

    const size_t tile_count = size_t(_tile_x_count) * _tile_y_count;
    std::vector<std::atomic<size_t>> cursors(tile_count);
    count_points([&](AccessPoint* point) { cursors[tileOf(*point)].fetch_add(1, std::memory_order_relaxed); });
    _tile_begin.resize(tile_count + 1);
    _tile_end.resize(tile_count);
    for (size_t tile = 0; tile < tile_count; ++tile) {
      _tile_begin[tile + 1] = _tile_begin[tile] + cursors[tile].load(std::memory_order_relaxed);
      _tile_end[tile] = _tile_begin[tile + 1];
      cursors[tile].store(_tile_begin[tile], std::memory_order_relaxed);
    }
    _entries.resize(_tile_begin.back());
    scatter_points([&](int32_t net_idx, AccessPoint* point) {
      const auto index = cursors[tileOf(*point)].fetch_add(1, std::memory_order_relaxed);
      _entries[index] = {net_idx, point};
    });
    _size = _entries.size();
  }

  bool remove(int32_t net_idx, AccessPoint* point);
  void insert(int32_t net_idx, AccessPoint* point);
  void clear();

  template <typename Callback>
  void forEachInRect(const PlanarRect& rect, Callback&& fn) const
  {
    if (_size == 0 || rect.get_ll_x() > rect.get_ur_x() || rect.get_ll_y() > rect.get_ur_y()) {
      return;
    }
    const auto visit = [&](const Entry& entry) {
      if (RTUTIL.isInside(rect, entry.point->get_real_coord())) {
        fn(entry.net_idx, entry.point);
      }
    };
    const int32_t last_x = coordToTile(rect.get_ur_x(), _origin_x, _tile_width, _tile_x_count);
    const int32_t last_y = coordToTile(rect.get_ur_y(), _origin_y, _tile_height, _tile_y_count);
    const int32_t first_y = coordToTile(rect.get_ll_y(), _origin_y, _tile_height, _tile_y_count);
    for (int32_t x = coordToTile(rect.get_ll_x(), _origin_x, _tile_width, _tile_x_count); x <= last_x; ++x) {
      for (int32_t y = first_y; y <= last_y; ++y) {
        const size_t tile = size_t(x) * _tile_y_count + y;
        if (!_tile_end.empty()) {
          for (size_t i = _tile_begin[tile]; i < _tile_end[tile]; ++i) {
            visit(_entries[i]);
          }
        }
        if (!_overflow.empty()) {
          if (auto spill = _overflow.find(tile); spill != _overflow.end()) {
            for (const Entry& entry : spill->second) {
              visit(entry);
            }
          }
        }
      }
    }
  }

 private:
  static int32_t coordToTile(int32_t coord, int32_t origin, int64_t width, int32_t count)
  {
    return coord <= origin ? 0 : std::min<int64_t>((int64_t(coord) - origin) / width, count - 1);
  }

  size_t tileOf(const AccessPoint& point) const
  {
    return size_t(coordToTile(point.get_real_x(), _origin_x, _tile_width, _tile_x_count)) * _tile_y_count
           + coordToTile(point.get_real_y(), _origin_y, _tile_height, _tile_y_count);
  }

  int32_t _origin_x = 0;
  int32_t _origin_y = 0;
  int32_t _tile_x_count = 1;
  int32_t _tile_y_count = 1;
  int64_t _tile_width = 1;
  int64_t _tile_height = 1;
  std::vector<size_t> _tile_begin;
  std::vector<size_t> _tile_end;
  std::vector<Entry> _entries;
  std::unordered_map<size_t, std::vector<Entry>> _overflow;
  size_t _size = 0;
};

class PAModel
{
 public:
  using NetPinAccessResults = std::vector<std::vector<std::vector<Segment<LayerCoord>>>>;

  using NetPinAccessPatches = std::vector<std::vector<std::vector<EXTLayerRect>>>;

  PAModel() = default;
  // getter
  PAComParam& get_pa_com_param() { return _pa_com_param; }
  std::vector<PANet>& get_pa_net_list() { return _pa_net_list; }
  bool get_initial_routing() const { return _initial_routing; }
  int32_t get_iter() const { return _iter; }
  PAIterParam& get_pa_iter_param() { return _pa_iter_param; }
  GridMap<PABox>& get_pa_box_map() { return _pa_box_map; }
  std::vector<std::vector<PABoxId>>& get_pa_box_id_list_list() { return _pa_box_id_list_list; }
  std::vector<int32_t>& get_gcell_x_box_idx_list() { return _gcell_x_box_idx_list; }
  std::vector<int32_t>& get_gcell_y_box_idx_list() { return _gcell_y_box_idx_list; }
  PAAccessPointGrid& get_access_point_grid() { return _access_point_grid; }
  PAEnvironmentGrid& get_environment_grid() { return _environment_grid; }
  NetPinAccessResults& get_net_pin_access_results() { return _net_pin_access_results; }
  NetPinAccessPatches& get_net_pin_access_patches() { return _net_pin_access_patches; }
  std::vector<Violation>& get_route_violation_list() { return _route_violation_list; }
  NetPinAccessResults& get_best_net_pin_access_results() { return _best_net_pin_access_results; }
  NetPinAccessPatches& get_best_net_pin_access_patches() { return _best_net_pin_access_patches; }
  std::vector<Violation>& get_best_route_violation_list() { return _best_route_violation_list; }
  bool get_best_result_valid() const { return _best_result_valid; }
  // setter
  void set_pa_com_param(const PAComParam& pa_com_param) { _pa_com_param = pa_com_param; }
  void set_pa_net_list(std::vector<PANet>&& pa_net_list)
  {
    _pa_net_list = std::move(pa_net_list);
    _net_pin_access_results.resize(_pa_net_list.size());
    _best_net_pin_access_results.resize(_pa_net_list.size());
    _net_pin_access_patches.resize(_pa_net_list.size());
    _best_net_pin_access_patches.resize(_pa_net_list.size());
    _net_dirty_since_best = std::make_unique<std::atomic<uint8_t>[]>(_pa_net_list.size());
#pragma omp parallel for schedule(dynamic, 256)
    for (size_t net_idx = 0; net_idx < _pa_net_list.size(); net_idx++) {
      size_t pin_count = _pa_net_list[net_idx].get_pa_pin_list().size();
      _net_pin_access_results[net_idx].resize(pin_count);
      _best_net_pin_access_results[net_idx].resize(pin_count);
      _net_pin_access_patches[net_idx].resize(pin_count);
      _best_net_pin_access_patches[net_idx].resize(pin_count);
      markNetDirtySinceBest(net_idx);
    }
  }
  void set_initial_routing(const bool initial_routing) { _initial_routing = initial_routing; }
  void set_iter(const int32_t iter) { _iter = iter; }
  void set_pa_iter_param(const PAIterParam& pa_iter_param) { _pa_iter_param = pa_iter_param; }
  void set_pa_box_id_list_list(const std::vector<std::vector<PABoxId>>& pa_box_id_list_list) { _pa_box_id_list_list = pa_box_id_list_list; }
  void set_gcell_x_box_idx_list(const std::vector<int32_t>& gcell_x_box_idx_list) { _gcell_x_box_idx_list = gcell_x_box_idx_list; }
  void set_gcell_y_box_idx_list(const std::vector<int32_t>& gcell_y_box_idx_list) { _gcell_y_box_idx_list = gcell_y_box_idx_list; }
  void set_best_result_valid(bool best_result_valid) { _best_result_valid = best_result_valid; }

  void markNetDirtySinceBest(size_t net_idx) { _net_dirty_since_best[net_idx].store(1, std::memory_order_relaxed); }
  bool isNetDirtySinceBest(size_t net_idx) const { return _net_dirty_since_best[net_idx].load(std::memory_order_relaxed) != 0; }
  void clearNetDirtySinceBest(size_t net_idx) { _net_dirty_since_best[net_idx].store(0, std::memory_order_relaxed); }

 private:
  PAComParam _pa_com_param;
  std::vector<PANet> _pa_net_list;
  bool _initial_routing = true;
  int32_t _iter = -1;
  PAIterParam _pa_iter_param;
  GridMap<PABox> _pa_box_map;
  std::vector<std::vector<PABoxId>> _pa_box_id_list_list;
  std::vector<int32_t> _gcell_x_box_idx_list;
  std::vector<int32_t> _gcell_y_box_idx_list;
  PAAccessPointGrid _access_point_grid;
  PAEnvironmentGrid _environment_grid;
  NetPinAccessResults _net_pin_access_results;
  NetPinAccessPatches _net_pin_access_patches;
  std::vector<Violation> _route_violation_list;
  NetPinAccessResults _best_net_pin_access_results;
  NetPinAccessPatches _best_net_pin_access_patches;
  std::vector<Violation> _best_route_violation_list;
  std::unique_ptr<std::atomic<uint8_t>[]> _net_dirty_since_best;
  bool _best_result_valid = false;
};

}  // namespace irt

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

#include "FIMaster.hpp"
#include "FIRow.hpp"
#include "MJHeader.hpp"

namespace imj {

struct FillerStats
{
  int32_t inserted = 0;
  int64_t unfilled_sites = 0;
  int64_t short_gaps = 0;
  double inserted_area_dbu2 = 0;
};

struct FIRowYBand
{
  int32_t origin_y = 0;
  int32_t max_end_y = 0;
  size_t begin_idx = 0;
  size_t end_idx = 0;
  bool disjoint_x = true;
};

class FIModel
{
 public:
  FIModel() = default;
  ~FIModel() = default;
  FillerStats& stats() { return _stats; }
  // getter
  std::vector<FIMaster>& get_filler_master_list() { return _filler_master_list; }
  std::vector<FIRow>& get_row_list() { return _row_list; }
  const std::vector<FIRowYBand>& get_row_y_band_list() const { return _row_y_band_list; }
  int32_t get_max_row_height() const { return _max_row_height; }
  bool has_overlapping_rows() const { return _has_overlapping_rows; }
  int32_t get_min_filler_site_count() const { return _min_filler_site_count; }
  int32_t get_inserted_filler_num() const { return _stats.inserted; }
  // setter
  void set_filler_master_list(const std::vector<FIMaster>& filler_master_list) { _filler_master_list = filler_master_list; }
  void set_row_list(const std::vector<FIRow>& row_list)
  {
    _row_list = row_list;
    rebuildRowIndex();
  }
  void set_row_list(std::vector<FIRow>&& row_list)
  {
    _row_list = std::move(row_list);
    rebuildRowIndex();
  }
  void set_min_filler_site_count(const int32_t min_filler_site_count) { _min_filler_site_count = min_filler_site_count; }
  void set_inserted_filler_num(const int32_t inserted_filler_num) { _stats.inserted = inserted_filler_num; }
  // function
  void addInsertedFillerNum() { ++_stats.inserted; }
  void rebuildRowIndex()
  {
    _row_y_band_list.clear();
    _max_row_height = 0;
    _has_overlapping_rows = false;
    int32_t prev_band_max_end_y = std::numeric_limits<int32_t>::min();
    for (size_t idx = 0; idx < _row_list.size();) {
      const int32_t y = _row_list[idx].get_origin_y();
      if (!_row_y_band_list.empty() && y < prev_band_max_end_y) {
        _has_overlapping_rows = true;
      }
      FIRowYBand band;
      band.origin_y = y;
      band.max_end_y = _row_list[idx].get_end_y();
      band.begin_idx = idx;
      band.disjoint_x = true;
      int32_t prev_end_x = _row_list[idx].get_end_x();
      _max_row_height = std::max(_max_row_height, _row_list[idx].get_row_height());
      ++idx;
      while (idx < _row_list.size() && _row_list[idx].get_origin_y() == y) {
        _max_row_height = std::max(_max_row_height, _row_list[idx].get_row_height());
        band.max_end_y = std::max(band.max_end_y, _row_list[idx].get_end_y());
        if (_row_list[idx].get_origin_x() < prev_end_x) {
          band.disjoint_x = false;
          _has_overlapping_rows = true;
        }
        prev_end_x = std::max(prev_end_x, _row_list[idx].get_end_x());
        ++idx;
      }
      band.end_idx = idx;
      prev_band_max_end_y = std::max(prev_band_max_end_y, band.max_end_y);
      _row_y_band_list.push_back(band);
    }
  }

 private:
  std::vector<FIMaster> _filler_master_list;
  std::vector<FIRow> _row_list;
  std::vector<FIRowYBand> _row_y_band_list;
  int32_t _max_row_height = 0;
  bool _has_overlapping_rows = false;
  int32_t _min_filler_site_count = 1;
  FillerStats _stats;
};

}  // namespace imj

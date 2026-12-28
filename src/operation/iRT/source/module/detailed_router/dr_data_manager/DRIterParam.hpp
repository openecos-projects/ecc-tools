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
#include <cstdint>

namespace irt {

class DRIterParam
{
 public:
  DRIterParam() = default;
  DRIterParam(double prefer_wire_unit, double non_prefer_wire_unit, double off_track_wire_unit, double bend_unit, double via_unit, int32_t size, int32_t offset,
              int32_t schedule_interval,
              double fixed_rect_unit, double routed_rect_unit, double violation_unit, int32_t max_routed_times, int32_t max_candidate_patch_num,
              bool all_violation_update = false, bool reroute_clean_box = false)
  {
    _prefer_wire_unit = prefer_wire_unit;
    _non_prefer_wire_unit = non_prefer_wire_unit;
    _off_track_wire_unit = off_track_wire_unit;
    _bend_unit = bend_unit;
    _via_unit = via_unit;
    _size = size;
    _offset = offset;
    _offset_y = offset;
    _schedule_interval = schedule_interval;
    _fixed_rect_unit = fixed_rect_unit;
    _routed_rect_unit = routed_rect_unit;
    _violation_unit = violation_unit;
    _max_routed_times = max_routed_times;
    _max_candidate_patch_num = max_candidate_patch_num;
    _all_violation_update = all_violation_update;
    _reroute_clean_box = reroute_clean_box;
  }
  ~DRIterParam() = default;
  // getter
  double get_prefer_wire_unit() const { return _prefer_wire_unit; }
  double get_non_prefer_wire_unit() const { return _non_prefer_wire_unit; }
  double get_off_track_wire_unit() const { return _off_track_wire_unit; }
  double get_bend_unit() const { return _bend_unit; }
  double get_via_unit() const { return _via_unit; }
  int32_t get_size() const { return _size; }
  int32_t get_offset() const { return _offset; }
  int32_t get_offset_x() const { return _offset; }
  int32_t get_offset_y() const { return _offset_y; }
  int32_t get_schedule_interval() const { return _schedule_interval; }
  double get_fixed_rect_unit() const { return _fixed_rect_unit; }
  double get_routed_rect_unit() const { return _routed_rect_unit; }
  double get_effective_self_wire_unit() const { return _self_wire_unit > 0.0 ? _self_wire_unit : _routed_rect_unit; }
  double get_violation_unit() const { return _violation_unit; }
  int32_t get_max_routed_times() const { return _max_routed_times; }
  int32_t get_max_candidate_patch_num() const { return _max_candidate_patch_num; }
  bool get_all_violation_update() const { return _all_violation_update; }
  bool get_reroute_clean_box() const { return _reroute_clean_box; }
  bool is_final_clean() const { return _final_clean; }
  bool get_filter_minimal_clean_nets() const { return _filter_minimal_clean_nets; }
  void set_self_wire_unit(double unit) { _self_wire_unit = unit; }
  void set_final_clean(bool enabled = true) { _final_clean = _filter_minimal_clean_nets = enabled; }
  void set_filter_minimal_clean_nets(bool enabled = true) { _filter_minimal_clean_nets = enabled; }
  bool get_allow_pin_short_jog() const { return _allow_pin_short_jog; }
  void set_allow_pin_short_jog(bool enabled = true) { _allow_pin_short_jog = enabled; }
  void set_reroute_clean_box(bool enabled) { _reroute_clean_box = enabled; }
  void retain_routing_effort(const DRIterParam& previous)
  {
    _fixed_rect_unit = std::max(_fixed_rect_unit, previous._fixed_rect_unit);
    _routed_rect_unit = std::max(_routed_rect_unit, previous._routed_rect_unit);
    _violation_unit = std::max(_violation_unit, previous._violation_unit);
    _max_routed_times = std::max(_max_routed_times, previous._max_routed_times);
    _all_violation_update |= previous._all_violation_update;
  }
  // Change one cleanup window's phase without mutating the shared schedule.
  DRIterParam with_offset(int32_t offset) const { return with_window(_size, offset, offset); }
  DRIterParam with_window(int32_t size, int32_t offset_x, int32_t offset_y) const
  {
    DRIterParam result = *this;
    result._size = size;
    result._offset = offset_x;
    result._offset_y = offset_y;
    return result;
  }

 private:
  double _prefer_wire_unit = 0;
  double _non_prefer_wire_unit = 0;
  double _off_track_wire_unit = 0;
  double _bend_unit = 0;
  double _via_unit = 0;
  int32_t _size = -1;
  int32_t _offset = -1;
  int32_t _offset_y = -1;
  int32_t _schedule_interval = -1;
  double _fixed_rect_unit = 0;
  double _routed_rect_unit = 0;
  double _self_wire_unit = 0.0;
  double _violation_unit = 0;
  int32_t _max_routed_times = 0;
  int32_t _max_candidate_patch_num = 0;
  bool _all_violation_update = false;
  bool _reroute_clean_box = false;
  bool _final_clean = false;
  bool _filter_minimal_clean_nets = false;
  bool _allow_pin_short_jog = false;
};

}  // namespace irt

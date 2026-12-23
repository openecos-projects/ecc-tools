// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the Mulan PSL v2 at:
//
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include "Direction.hpp"
#include "FPHeader.hpp"

namespace ifp {

class RoutingLayer
{
 public:
  RoutingLayer() = default;
  ~RoutingLayer() = default;
  // getter
  std::string& get_name() { return _name; }
  int32_t get_layer_idx() const { return _layer_idx; }
  int32_t get_order() const { return _order; }
  int32_t get_pitch_x() const { return _pitch_x; }
  int32_t get_pitch_y() const { return _pitch_y; }
  int32_t get_min_width() const { return _min_width; }
  int32_t get_wire_width() const { return _wire_width; }
  int32_t get_max_width() const { return _max_width; }
  double get_resistance_per_sq() const { return _resistance_per_sq; }
  double get_capacitance_per_sq_um() const { return _capacitance_per_sq_um; }
  double get_edge_capacitance_per_um() const { return _edge_capacitance_per_um; }
  int32_t get_min_area() const { return _min_area; }
  int32_t get_prefer_track_pitch() const { return _prefer_track_pitch; }
  int32_t get_nonprefer_track_pitch() const { return _nonprefer_track_pitch; }
  int32_t get_prefer_track_offset() const { return _prefer_track_offset; }
  int32_t get_offset_x() const { return _offset_x; }
  int32_t get_offset_y() const { return _offset_y; }
  int32_t get_spacing() const { return _spacing; }
  int32_t get_io_spacing() const { return std::max(_spacing, _io_spacing); }
  int32_t get_min_enclosed_area() const { return _min_enclosed_area; }
  double get_resistance() const { return _resistance; }
  Direction get_prefer_direction() const { return _prefer_direction; }

  // const getter
  const std::string& get_name() const { return _name; }

  // setter
  void set_name(std::string name) { _name = name; }
  void set_layer_idx(int32_t layer_idx) { _layer_idx = layer_idx; }
  void set_order(int32_t order) { _order = order; }
  void set_pitch_x(int32_t pitch_x) { _pitch_x = pitch_x; }
  void set_pitch_y(int32_t pitch_y) { _pitch_y = pitch_y; }
  void set_min_width(int32_t min_width) { _min_width = min_width; }
  void set_wire_width(int32_t wire_width) { _wire_width = wire_width; }
  void set_max_width(int32_t max_width) { _max_width = max_width; }
  void set_resistance_per_sq(double resistance) { _resistance_per_sq = resistance; }
  void set_capacitance_per_sq_um(double capacitance) { _capacitance_per_sq_um = capacitance; }
  void set_edge_capacitance_per_um(double edge_capacitance) { _edge_capacitance_per_um = edge_capacitance; }
  void set_min_area(int32_t min_area) { _min_area = min_area; }
  void set_prefer_track_pitch(int32_t prefer_track_pitch) { _prefer_track_pitch = prefer_track_pitch; }
  void set_nonprefer_track_pitch(int32_t nonprefer_track_pitch) { _nonprefer_track_pitch = nonprefer_track_pitch; }
  void set_prefer_track_offset(int32_t prefer_track_offset) { _prefer_track_offset = prefer_track_offset; }
  void set_offset_x(int32_t offset_x) { _offset_x = offset_x; }
  void set_offset_y(int32_t offset_y) { _offset_y = offset_y; }
  void set_spacing(int32_t spacing) { _spacing = spacing; }
  void set_io_spacing(int32_t spacing) { _io_spacing = spacing; }
  void set_min_enclosed_area(int32_t area) { _min_enclosed_area = area; }
  void set_resistance(double resistance) { _resistance = resistance; }
  void set_prefer_direction(Direction prefer_direction) { _prefer_direction = prefer_direction; }

  // function

 private:
  std::string _name;
  int32_t _layer_idx = -1;
  int32_t _order = -1;
  int32_t _pitch_x = -1;
  int32_t _pitch_y = -1;
  int32_t _min_width = -1;
  int32_t _wire_width = -1;
  int32_t _max_width = 0;
  double _resistance_per_sq = 0.0;
  double _capacitance_per_sq_um = 0.0;
  double _edge_capacitance_per_um = 0.0;
  int32_t _min_area = 0;
  int32_t _prefer_track_pitch = -1;
  int32_t _nonprefer_track_pitch = -1;
  int32_t _prefer_track_offset = -1;
  int32_t _offset_x = -1;
  int32_t _offset_y = -1;
  int32_t _spacing = -1;
  // Conservative bounds for independent IO PG paths, including wide-wire,
  // parallel-run and end-of-line spacing rules imported from LEF.
  int32_t _io_spacing = 0;
  int32_t _min_enclosed_area = 0;
  double _resistance = -1.0;
  Direction _prefer_direction = Direction::kNone;
};

}  // namespace ifp

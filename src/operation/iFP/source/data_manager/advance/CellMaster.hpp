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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include "FPHeader.hpp"
#include "IOPinDirection.hpp"
#include "InstancePinShape.hpp"
#include "PGNetType.hpp"

namespace ifp {

// IDB transforms the pin via center and leaves the master cut offsets unchanged.
struct PinViaCut
{
  int32_t center_x = 0;
  int32_t center_y = 0;
  InstancePinShape relative_cut;
};

class CellMaster
{
 public:
  CellMaster() = default;
  ~CellMaster() = default;
  // getter
  std::string& get_name() { return _name; }
  int32_t get_width() const { return _width; }
  int32_t get_height() const { return _height; }
  int64_t get_origin_x() const { return _origin_x; }
  int64_t get_origin_y() const { return _origin_y; }
  bool get_pad() const { return _pad; }
  bool get_pad_filler() const { return _pad_filler; }
  bool get_spacer() const { return _spacer; }
  bool get_corner() const { return _corner; }
  bool get_block() const { return _block; }
  bool get_sequential() const { return _sequential; }
  int32_t get_signal_pin_count() const { return _signal_pin_count; }
  std::vector<InstancePinShape>& get_signal_pin_shapes() { return _signal_pin_shapes; }
  std::vector<InstancePinShape>& get_obs_only_shapes() { return _obs_only_shapes; }
  std::map<std::string, IOPinDirection>& get_pin_directions() { return _pin_directions; }
  std::map<std::string, std::pair<double, double>>& get_pin_centers_dbu() { return _pin_centers_dbu; }
  std::map<std::string, PGNetType>& get_pg_pin_types() { return _pg_pin_types; }
  const std::map<std::string, PGNetType>& get_pg_pin_types() const { return _pg_pin_types; }
  std::vector<InstancePinShape>& get_pg_pin_shapes() { return _pg_pin_shapes; }
  const std::vector<InstancePinShape>& get_pg_pin_shapes() const { return _pg_pin_shapes; }
  std::vector<InstancePinShape>& get_pin_cut_shapes() { return _pin_cut_shapes; }
  const std::vector<InstancePinShape>& get_pin_cut_shapes() const { return _pin_cut_shapes; }
  std::vector<PinViaCut>& get_pin_via_cuts() { return _pin_via_cuts; }
  const std::vector<PinViaCut>& get_pin_via_cuts() const { return _pin_via_cuts; }
  std::vector<InstancePinShape>& get_obstruction_shapes() { return _obstruction_shapes; }
  const std::vector<InstancePinShape>& get_obstruction_shapes() const { return _obstruction_shapes; }
  std::vector<InstancePinShape>& get_cut_obstruction_shapes() { return _cut_obstruction_shapes; }
  const std::vector<InstancePinShape>& get_cut_obstruction_shapes() const { return _cut_obstruction_shapes; }
  bool get_symmetry_x() const { return _symmetry_x; }
  bool get_symmetry_y() const { return _symmetry_y; }
  bool get_symmetry_r90() const { return _symmetry_r90; }
  const std::string& get_site_name() const { return _site_name; }

  // const getter
  const std::string& get_name() const { return _name; }
  const std::vector<InstancePinShape>& get_signal_pin_shapes() const { return _signal_pin_shapes; }
  const std::vector<InstancePinShape>& get_obs_only_shapes() const { return _obs_only_shapes; }
  const std::map<std::string, IOPinDirection>& get_pin_directions() const { return _pin_directions; }
  const std::map<std::string, std::pair<double, double>>& get_pin_centers_dbu() const { return _pin_centers_dbu; }

  // setter
  void set_name(std::string name) { _name = name; }
  void set_width(int32_t width) { _width = width; }
  void set_height(int32_t height) { _height = height; }
  void set_origin_x(int64_t origin_x) { _origin_x = origin_x; }
  void set_origin_y(int64_t origin_y) { _origin_y = origin_y; }
  void set_pad(bool pad) { _pad = pad; }
  void set_pad_filler(bool pad_filler) { _pad_filler = pad_filler; }
  void set_spacer(bool spacer) { _spacer = spacer; }
  void set_corner(bool corner) { _corner = corner; }
  void set_block(bool block) { _block = block; }
  void set_sequential(bool sequential) { _sequential = sequential; }
  void set_signal_pin_count(int32_t count) { _signal_pin_count = count; }
  void set_signal_pin_shapes(const std::vector<InstancePinShape>& shapes) { _signal_pin_shapes = shapes; }
  void set_pin_cut_shapes(const std::vector<InstancePinShape>& shapes) { _pin_cut_shapes = shapes; }
  void set_pin_via_cuts(const std::vector<PinViaCut>& cuts) { _pin_via_cuts = cuts; }
  void set_obs_only_shapes(const std::vector<InstancePinShape>& shapes) { _obs_only_shapes = shapes; }
  void set_cut_obstruction_shapes(const std::vector<InstancePinShape>& shapes) { _cut_obstruction_shapes = shapes; }
  void set_pin_directions(const std::map<std::string, IOPinDirection>& directions) { _pin_directions = directions; }
  void set_pin_centers_dbu(const std::map<std::string, std::pair<double, double>>& centers) { _pin_centers_dbu = centers; }
  void set_symmetry_x(bool value) { _symmetry_x = value; }
  void set_symmetry_y(bool value) { _symmetry_y = value; }
  void set_symmetry_r90(bool value) { _symmetry_r90 = value; }
  void set_site_name(const std::string& name) { _site_name = name; }

  // function

 private:
  std::string _name;
  int32_t _width = -1;
  int32_t _height = -1;
  int64_t _origin_x = 0;
  int64_t _origin_y = 0;
  bool _pad = false;
  bool _pad_filler = false;
  bool _spacer = false;
  bool _corner = false;
  bool _block = false;
  bool _sequential = false;
  int32_t _signal_pin_count = 0;
  std::vector<InstancePinShape> _signal_pin_shapes;
  std::vector<InstancePinShape> _obs_only_shapes;
  std::map<std::string, IOPinDirection> _pin_directions;
  std::map<std::string, std::pair<double, double>> _pin_centers_dbu;
  std::map<std::string, PGNetType> _pg_pin_types;
  std::vector<InstancePinShape> _pg_pin_shapes;
  std::vector<InstancePinShape> _pin_cut_shapes;
  std::vector<PinViaCut> _pin_via_cuts;
  std::vector<InstancePinShape> _obstruction_shapes;
  std::vector<InstancePinShape> _cut_obstruction_shapes;
  bool _symmetry_x = false;
  bool _symmetry_y = false;
  bool _symmetry_r90 = false;
  std::string _site_name;
};

}  // namespace ifp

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
 * @project		iDB
 * @file		IdbPins.h
 * @date		25/05/2021
 * @version		0.1
* @description


        Describe Pins information,.
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
#include "IdbPins.h"

#include <algorithm>
#include <cmath>

#include "IdbInstance.h"
#include "IdbNet.h"
#include "IdbSpecialNet.h"
#include "utility/logger/Logger.hpp"

using namespace std;
namespace idb {

struct IdbPin::PinExtra
{
  std::string pin_name;
  std::string net_name;
  IdbCoordinate<int32_t> location{-1, -1};
  std::vector<IdbLayerShape*> shapes;
  std::vector<IdbVia*> vias;
  bool shapes_cached = false;
  bool vias_cached = false;
};

IdbPin::IdbPin() = default;

IdbPin::~IdbPin()
{
  invalidate_port_geometry();
  if (_b_new_term) {
    delete _io_term;
  }
}

IdbPin::PinExtra& IdbPin::extra()
{
  if (!_extra) {
    _extra = std::make_unique<PinExtra>();
  }
  return *_extra;
}

const std::string& IdbPin::get_pin_name() const
{
  static const std::string empty;
  if (_extra && !_extra->pin_name.empty()) {
    return _extra->pin_name;
  }
  return _io_term != nullptr ? _io_term->get_name() : empty;
}

void IdbPin::set_pin_name(std::string name)
{
  if (_io_term != nullptr && _io_term->get_name() == name) {
    if (_extra) {
      _extra->pin_name.clear();
    }
  } else {
    extra().pin_name = std::move(name);
  }
}

const std::string& IdbPin::get_net_name() const
{
  static const std::string empty;
  if (_net != nullptr) {
    return _net->get_net_name_ref();
  }
  if (_special_net != nullptr) {
    return _special_net->get_net_name_ref();
  }
  return _extra ? _extra->net_name : empty;
}

void IdbPin::set_net_name(std::string name)
{
  if (_net == nullptr && _special_net == nullptr && !name.empty()) {
    extra().net_name = std::move(name);
  } else if (_extra) {
    _extra->net_name.clear();
  }
}

void IdbPin::set_net(IdbNet* net)
{
  _net = net;
  if (_extra) {
    _extra->net_name.clear();
  }
}

void IdbPin::set_special_net(IdbSpecialNet* net)
{
  _special_net = net;
  if (_extra) {
    _extra->net_name.clear();
  }
}

IdbCoordinate<int32_t>* IdbPin::get_location()
{
  return &extra().location;
}

IdbCoordinate<int32_t>* IdbPin::get_cached_location()
{
  return _extra ? &_extra->location : nullptr;
}

IdbTerm* IdbPin::set_term(IdbTerm* term)
{
  std::string pin_name;
  if (_io_term != nullptr && _io_term != term && (term == nullptr || get_pin_name() != term->get_name())) {
    pin_name = get_pin_name();
  }
  if (_b_new_term && _io_term != nullptr && _io_term != term) {
    delete _io_term;
  }
  if (term == nullptr) {
    term = new IdbTerm();
    _b_new_term = true;
  } else if (term != _io_term) {
    _b_new_term = false;
  }

  if (_io_term != term) {
    invalidate_port_geometry();
  }
  _io_term = term;
  if (!pin_name.empty()) {
    set_pin_name(std::move(pin_name));
  } else if (_extra && _extra->pin_name == term->get_name()) {
    _extra->pin_name.clear();
  }
  return _io_term;
}

bool IdbPin::is_primary_input()
{
  if (is_io_pin()) {
    return IdbConnectDirection::kInput == _io_term->get_direction() ? true : false;
  }

  return false;
}

bool IdbPin::is_primary_output()
{
  if (is_io_pin()) {
    return IdbConnectDirection::kOutput == _io_term->get_direction() ? true : false;
  }

  return false;
}

bool IdbPin::is_flip_flop_clk()
{
  if (_instance != nullptr) {
    if (_instance->is_flip_flop() && _io_term->get_type() == IdbConnectType::kClock) {
      return true;
    }
  }

  return false;
}

bool IdbPin::is_multi_layer()
{
  return _io_term->is_multi_layer();
}

void IdbPin::set_orient_by_enum(int32_t lef_orient)
{
  _orient = IdbEnum::GetInstance()->get_site_property()->get_orient_idb_value(lef_orient);
}

bool IdbPin::set_bounding_box()
{
  set_pin_bounding_box();
  invalidate_port_geometry();
  _has_port_geometry = true;
  return true;
}

void IdbPin::set_average_coordinate(int32_t x, int32_t y)
{
  _average_coordinate.set_xy(x, y);

  if (!is_io_pin()) {
    IdbOrientTransform db_transform(_instance->get_orient(), _instance->get_coordinate(), _instance->get_cell_master()->get_width(),
                                    _instance->get_cell_master()->get_height());
    db_transform.transformCoordinate(&_average_coordinate);
  } else {
    IdbOrientTransform db_transform(this->get_orient(), this->get_location(), 0, 0);
    db_transform.transformCoordinate(&_average_coordinate);
  }
}

/// set pin coordinate in track grid for standard cell
void IdbPin::set_grid_coordinate(int32_t x, int32_t y)
{
  //   if (!_instance->get_cell_master()->is_core() || is_io_pin() || _instance->get_coordinate()->is_negative()) {
  if (is_io_pin() || (_instance != nullptr && _instance->get_coordinate()->is_negative())) {
    return;
  }

  if (x == -1 || y == -1) {
    if (_io_term != nullptr && (_io_term->is_power() || _io_term->is_ground())) {
      bool has_shape = false;
      bool masterslice_only = true;
      visit_port_shapes([&](const PortShape& port) {
        has_shape = true;
        const auto* layer = port.shape->get_layer();
        masterslice_only &= layer != nullptr && layer->get_type() == IdbLayerType::kLayerMasterslice;
      });
      if (has_shape && masterslice_only
          && std::all_of(_io_term->get_port_list().begin(), _io_term->get_port_list().end(),
                         [](IdbPort* port) { return port->get_via_list().empty(); })) {
        return;
      }
    }
    calculateGridCoordinate();

  } else {
    _grid_coordinate.set_xy(x, y);
  }

  //   IdbOrientTransform db_transform(_instance->get_orient(), _instance->get_coordinate(),
  //                                   _instance->get_cell_master()->get_width(),
  //                                   _instance->get_cell_master()->get_height());
  //   db_transform.transformCoordinate(_grid_coordinate);
  if (_grid_coordinate.get_x() == -1 || _grid_coordinate.get_y() == -1) {
    ECCLOG.warn(ecc::Loc::current(), "Error : no grid coordinate in this instance");
  }
}

int32_t getManhattanDistance(IdbCoordinate<int32_t>& a, IdbCoordinate<int32_t>& b)
{
  return std::abs(a.get_x() - b.get_x()) + std::abs(a.get_y() - b.get_y());
}

IdbLayerShape* IdbPin::get_bottom_routing_layer_shape()
{
  IdbLayerShape* bottom_layer = nullptr;

  for (IdbLayerShape* layer_shape : get_port_box_list()) {
    // A shape without a layer comes from a layer that failed to parse; it can
    // never be the bottom routing shape and must not be dereferenced.
    IdbLayer* layer = layer_shape == nullptr ? nullptr : layer_shape->get_layer();
    if (layer == nullptr || !layer->is_routing()) {
      continue;
    }
    if (bottom_layer == nullptr) {
      bottom_layer = layer_shape;
    } else if (bottom_layer->get_layer()->get_order() > layer->get_order()) {
      bottom_layer = layer_shape;
    }
  }

  if (bottom_layer == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "[IdbPin Error] : can not find layer shape for this Pin = ", get_pin_name());
  }

  return bottom_layer;
}

bool IdbPin::calculateGridCoordinate()
{
  /// find first routing layer
  auto port = routing_port_shape(true);
  if (port.shape == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "[IdbPin Error] : can not find layer shape for this Pin = ", get_pin_name());
    return false;
  }

  auto* routing_layer = static_cast<IdbLayerRouting*>(port.shape->get_layer());

  IdbTrackGrid* track_grid_prefer = routing_layer->get_prefer_track_grid();
  IdbTrackGrid* track_grid_nonprefer = routing_layer->get_nonprefer_track_grid();

  if (track_grid_prefer == nullptr || track_grid_nonprefer == nullptr) {
    /// set coordinate to shape
    if (!port.shape->get_rect_list().empty()) {
      _grid_coordinate = port.transform(port.shape->get_rect_list().front()).get_middle_point();
      return true;
    }

    ECCLOG.warn(ecc::Loc::current(), "Warning : No track grid.");
    return false;
  }

  int32_t start_x = 0;
  int32_t pitch_x = 0;
  int32_t start_y = 0;
  int32_t pitch_y = 0;

  if (track_grid_prefer->get_track()->is_track_direction_x()) {
    start_x = track_grid_prefer->get_track()->get_start();
    pitch_x = track_grid_prefer->get_track()->get_pitch();
    start_y = track_grid_nonprefer->get_track()->get_start();
    pitch_y = track_grid_nonprefer->get_track()->get_pitch();
  } else {
    start_x = track_grid_nonprefer->get_track()->get_start();
    pitch_x = track_grid_nonprefer->get_track()->get_pitch();
    start_y = track_grid_prefer->get_track()->get_start();
    pitch_y = track_grid_prefer->get_track()->get_pitch();
  }

  ///
  int32_t min_distance = INT32_MAX;
  bool found_point = false;
  std::optional<IdbCoordinate<int32_t>> fallback;
  for (IdbRect* source : port.shape->get_rect_list()) {
    auto projected = port.transform(source);
    auto* rect = &projected;
    if (rect->get_area() > 0) {
      fallback = rect->get_middle_point();
    }
    // int32_t low_index_x  = std::ceil((low_x - start_x) / pitch_x) * pitch_x + start_x;
    // int32_t high_index_x = std::floor((high_x - start_x) / pitch_x) * pitch_x + start_x;

    // int32_t low_index_y  = std::ceil((low_y - start_y) / pitch_y) * pitch_y + start_y;
    // int32_t high_index_y = std::floor((high_y - start_y) / pitch_y) * pitch_y + start_y;

    if (rect->get_low_x() < start_x || rect->get_low_y() < start_y) {
      continue;
    }

    int32_t low_index_x = (rect->get_low_x() - start_x) / pitch_x;
    int32_t high_index_x = (rect->get_high_x() - start_x) / pitch_x;
    int32_t low_index_y = (rect->get_low_y() - start_y) / pitch_y;
    int32_t high_index_y = (rect->get_high_y() - start_y) / pitch_y;

    if (low_index_x == high_index_x || low_index_y == high_index_y) {
      continue;
    }

    low_index_x = (low_index_x + 1) * pitch_x + start_x;
    high_index_x = high_index_x * pitch_x + start_x;

    low_index_y = (low_index_y + 1) * pitch_y + start_y;
    high_index_y = high_index_y * pitch_y + start_y;

    for (int i = low_index_x; i <= high_index_x; i += pitch_x) {
      for (int j = low_index_y; j <= high_index_y; j += pitch_y) {
        if (i < rect->get_low_x() || i > rect->get_high_x() || j < rect->get_low_y() || j > rect->get_high_y()) {
          ECCLOG.warn(ecc::Loc::current(), "Error pin grid coordinate, pin list empty.");
          continue;
        }
        IdbCoordinate<int32_t> point(i, j);
        found_point = true;
        const auto distance = getManhattanDistance(_average_coordinate, point);
        if (distance < min_distance) {
          min_distance = distance;
          _grid_coordinate = point;
        }
      }
    }
  }
  if (!found_point) {
    _grid_coordinate = fallback.value_or(_average_coordinate);
  }

  if (_grid_coordinate.get_x() == -1 || _grid_coordinate.get_y() == -1) {
    ECCLOG.warn(ecc::Loc::current(), "Error pin grid coordinate", get_pin_name());
  }

  return true;
}

void IdbPin::set_pin_bounding_box()
{
  IdbRect* rect = get_bounding_box();

  int32_t lacation_x = is_io_pin() ? get_location()->get_x() : _instance->get_coordinate()->get_x();
  int32_t lacation_y = is_io_pin() ? get_location()->get_y() : _instance->get_coordinate()->get_y();

  int32_t ll_x = lacation_x + _io_term->get_bounding_box()->get_low_x();
  int32_t ll_y = lacation_y + _io_term->get_bounding_box()->get_low_y();
  int32_t ur_x = lacation_x + _io_term->get_bounding_box()->get_high_x();
  int32_t ur_y = lacation_y + _io_term->get_bounding_box()->get_high_y();

  rect->set_rect(ll_x, ll_y, ur_x, ur_y);

  if (!is_io_pin()) {
    IdbOrientTransform db_transform(_instance->get_orient(), _instance->get_coordinate(), _instance->get_cell_master()->get_width(),
                                    _instance->get_cell_master()->get_height());
    db_transform.transformRect(rect);
  } else {
    IdbOrientTransform db_transform(this->get_orient(), this->get_location(), 0, 0);
    db_transform.transformRect(rect);
  }
}

IdbRect IdbPin::PortShape::transform(IdbRect* source) const
{
  IdbRect rect(source);
  if (origin != nullptr) {
    rect.moveByStep(origin->get_x(), origin->get_y());
    IdbOrientTransform transform(orient, origin, width, height);
    transform.transformRect(&rect);
  }
  return rect;
}

void IdbPin::visit_port_shapes(const std::function<void(const PortShape&)>& visit)
{
  if (_extra && _extra->shapes_cached) {
    for (auto* shape : _extra->shapes) {
      if (shape != nullptr) {
        visit({shape});
      }
    }
    return;
  }
  if (!_has_port_geometry || _io_term == nullptr || (is_io_pin() && !_io_term->is_placed())) {
    return;
  }

  for (auto* port : _io_term->get_port_list()) {
    PortShape projected;
    if (is_io_pin()) {
      projected.origin = _io_term->is_port_exist() ? port->get_coordinate() : get_location();
      projected.orient = _io_term->is_port_exist() ? port->get_orient() : get_orient();
    } else if (_instance != nullptr && _instance->get_cell_master() != nullptr) {
      projected.origin = _instance->get_coordinate();
      projected.orient = _instance->get_orient();
      projected.width = _instance->get_cell_master()->get_width();
      projected.height = _instance->get_cell_master()->get_height();
    } else {
      continue;
    }

    for (auto* shape : port->get_layer_shape()) {
      if (shape != nullptr) {
        projected.shape = shape;
        visit(projected);
      }
    }
  }
}

IdbPin::PortShape IdbPin::routing_port_shape(bool bottom)
{
  PortShape result;
  visit_port_shapes([&](const PortShape& port) {
    auto* layer = port.shape->get_layer();
    if (layer != nullptr && layer->is_routing()
        && (result.shape == nullptr || (bottom && layer->get_order() < result.shape->get_layer()->get_order()))) {
      result = port;
    }
  });
  return result;
}

const std::vector<IdbLayerShape*>& IdbPin::cached_port_boxes() const
{
  static const std::vector<IdbLayerShape*> empty;
  return _extra ? _extra->shapes : empty;
}

std::vector<IdbLayerShape*>& IdbPin::get_port_box_list()
{
  auto& data = extra();
  if (!data.shapes_cached) {
    visit_port_shapes([&](const PortShape& port) {
      auto* shape = new IdbLayerShape();
      shape->set_layer(port.shape->get_layer());
      for (auto* rect : port.shape->get_rect_list()) {
        shape->add_rect(port.transform(rect));
      }
      data.shapes.emplace_back(shape);
    });
    data.shapes_cached = true;
  }
  return data.shapes;
}

void IdbPin::clear_port_layer_shape()
{
  _has_port_geometry = false;
  if (_extra) {
    for (auto* shape : _extra->shapes) {
      delete shape;
    }
    _extra->shapes.clear();
    _extra->shapes_cached = false;
  }
}

void IdbPin::invalidate_port_geometry()
{
  const bool was_initialized = _has_port_geometry;
  clear_port_layer_shape();
  _has_port_geometry = was_initialized;
  if (_extra) {
    for (auto* via : _extra->vias) {
      delete via;
    }
    _extra->vias.clear();
    _extra->vias_cached = false;
  }
}

void IdbPin::set_port_layer_shape()
{
  clear_port_layer_shape();
  _has_port_geometry = true;
}

std::vector<IdbVia*>& IdbPin::get_via_list()
{
  auto& data = extra();
  if (!data.vias_cached && _has_port_geometry) {
    set_port_vias();
  }
  return data.vias;
}

void IdbPin::set_port_vias()
{
  auto& data = extra();
  for (auto* via : data.vias) {
    delete via;
  }
  data.vias.clear();
  data.vias_cached = true;
  if (_io_term == nullptr || (!is_io_pin() && _instance == nullptr)) {
    return;
  }

  auto cloneVia = [&](IdbVia* via, int32_t x_off = 0, int32_t y_off = 0) {
    auto* pin_via = via->clone();
    auto* coord = pin_via->get_coordinate();
    coord->get_x() += x_off;
    coord->get_y() += y_off;

    if (!is_io_pin()) {
      IdbOrientTransform db_transform(_instance->get_orient(), _instance->get_coordinate(), _instance->get_cell_master()->get_width(),
                                      _instance->get_cell_master()->get_height());
      db_transform.transformCoordinate(coord);
    } else {
      IdbOrientTransform db_transform(this->get_orient(), this->get_location(), 0, 0);
      db_transform.transformCoordinate(coord);
    }

    return pin_via;
  };
  if (is_io_pin()) {
    if (!_io_term->is_placed())
      return;

    if (_io_term->is_port_exist()) {
      for (IdbPort* port : _io_term->get_port_list()) {
        for (IdbVia* via : port->get_via_list()) {
          auto* coord = port->get_coordinate();
          data.vias.push_back(cloneVia(via, coord->get_x(), coord->get_y()));
        }
      }
    } else {
      for (IdbPort* port : _io_term->get_port_list()) {
        for (IdbVia* via : port->get_via_list()) {
          data.vias.push_back(cloneVia(via, get_location()->get_x(), get_location()->get_y()));
        }
      }
    }
  } else {
    for (IdbPort* port : _io_term->get_port_list()) {
      for (IdbVia* via : port->get_via_list()) {
        data.vias.push_back(cloneVia(via, _instance->get_coordinate()->get_x(), _instance->get_coordinate()->get_y()));
      }
    }
  }
}

void IdbPin::adjustIOStripe(IdbCoordinate<int32_t>* start, IdbCoordinate<int32_t>* end)
{
  if (start->get_y() == end->get_y()) {
    // horizontal
    start->set_y(_average_coordinate.get_y());
    end->set_y(_average_coordinate.get_y());

  } else {
    /// vertical
    start->set_x(_average_coordinate.get_x());
    end->set_x(_average_coordinate.get_x());
  }
}

bool IdbPin::isIntersected(int x, int y, IdbLayer* layer)
{
  for (IdbLayerShape* layer_shape : get_port_box_list()) {
    auto is_intersected = layer_shape->isIntersected(x, y, layer);
    if (is_intersected) {
      return true;
    }
  }

  return false;
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
IdbPins::IdbPins()
{
}

IdbPins::~IdbPins()
{
  _pin_list.clear();
}

uint32_t IdbPins::get_net_pin_num()
{
  uint32_t num = 0;
  for (auto pin : _pin_list) {
    auto* term = pin->get_term();
    if (term != nullptr && (term->is_power() || term->is_ground() || term->is_pdn())) {
      continue;
    }

    num++;
  }

  return num;
}

uint IdbPins::get_connected_pin_num()
{
  uint32_t num = 0;
  for (auto pin : _pin_list) {
    if (pin->get_net() == nullptr) {
      continue;
    }

    num++;
  }

  return num;
}

IdbPin* IdbPins::find_pin(IdbPin* pin)
{
  if (pin == nullptr) {
    return nullptr;
  }

  if (_pin_ref_index != nullptr) {
    return _pin_ref_index->contains(pin) ? pin : nullptr;
  }

  return std::find(_pin_list.begin(), _pin_list.end(), pin) == _pin_list.end() ? nullptr : pin;
}

IdbPin* IdbPins::find_pin(string pin_name, std::string instance_name)
{
  for (IdbPin* pin : _pin_list) {
    if (pin->get_pin_name() == pin_name) {
      if (instance_name == "") {
        return pin;
      } else {
        auto* instance = pin->get_instance();
        if (instance != nullptr && instance->get_name() == instance_name) {
          return pin;
        }
      }
    }
  }

  return nullptr;
}

bool IdbPins::contains(IdbPin* pin)
{
  return find_pin(pin) != nullptr;
}

bool IdbPins::contains(std::string pin_name, std::string instance_name)
{
  return find_pin(pin_name, instance_name) != nullptr;
}

IdbPin* IdbPins::find_pin_by_term(string term_name)
{
  for (IdbPin* pin : _pin_list) {
    if (pin != nullptr && pin->get_term() != nullptr && pin->get_term_name() == term_name) {
      return pin;
    }
  }

  return nullptr;
}

std::pair<IdbPin*, IdbRect*> IdbPins::find_pin_by_coordinate(IdbCoordinate<int32_t>* coordinate, IdbLayer* layer)
{
  std::pair<IdbPin*, IdbRect*> pin_info(nullptr, nullptr);

  for (IdbPin* pin : _pin_list) {
    if (pin != nullptr && pin->get_term()->is_placed()) {
      for (IdbLayerShape* layer_shape : pin->get_port_box_list()) {
        IdbRect* rect = layer_shape->contains(coordinate, layer);
        if (rect != nullptr) {
          pin_info.first = pin;
          pin_info.second = rect;
        }
      }
    }

    // if (pin->get_term()->is_special_net() || pin->get_term()->is_port_exist()) {
    //   num++;
    //   for (IdbPort* port : pin->get_term()->get_port_list()) {
    //     for (IdbLayerShape* layer_shape : port->get_layer_shape()) {
    //       IdbRect* rect = layer_shape->contains(coordinate, layer);
    //       if (rect != nullptr) {
    //         pin_info.first  = pin;
    //         pin_info.second = rect;
    //       }
    //     }
    //   }
    // }
    // else {
    //   IdbRect* bounding_box = pin->get_bounding_box();
    //   if (bounding_box->containPoint(coordinate)) {
    //     pin_info.first  = pin;
    //     pin_info.second = bounding_box;
    //   }
    // }
  }

  return pin_info;
}

IdbPin* IdbPins::find_pin_by_coordinate_list(vector<IdbCoordinate<int32_t>*>& coordinate_list, IdbLayer* layer)
{
  int32_t point_size = coordinate_list.size();
  if (point_size < _POINT_MAX_) {
    ECCLOG.warn(ecc::Loc::current(), "Error : size of point list should be larger than 2 to connect IO pin.");
    return nullptr;
  }

  IdbCoordinate<int32_t>* point_start = coordinate_list[0];
  std::pair<IdbPin*, IdbRect*> pin_info_start = find_pin_by_coordinate(point_start, layer);
  if (pin_info_start.first != nullptr && pin_info_start.second != nullptr) {
    // /// adjust coordinate by pin
    // IdbRect* rect = pin_info_start.second;
    // bool change_follow = coordinate_list.size() == _POINT_MAX_ ? false : true;
    // rect->adjustCoordinate(point_start, coordinate_list[1], change_follow);
    return pin_info_start.first;
  }

  IdbCoordinate<int32_t>* point_end = coordinate_list[point_size - 1];
  std::pair<IdbPin*, IdbRect*> pin_info_end = find_pin_by_coordinate(point_end, layer);
  if (pin_info_end.first != nullptr && pin_info_end.second != nullptr) {
    // /// adjust coordinate by pin
    // IdbRect* rect = pin_info_end.second;
    // bool change_follow = coordinate_list.size() == _POINT_MAX_ ? false : true;
    // rect->adjustCoordinate(point_end, coordinate_list[point_size - 2], change_follow);
    return pin_info_end.first;
  }

  return nullptr;
}

IdbPin* IdbPins::add_pin_list(IdbPin* pin)
{
  if (pin == nullptr) {
    IdbPin* pPin = new IdbPin();
    _pin_list.emplace_back(pPin);
    update_pin_ref_index(pPin);
    return pPin;
  }

  return add_pin_ref_unique(pin);
}

IdbPin* IdbPins::add_pin_list(string pin_name)
{
  IdbPin* pPin = find_pin(pin_name);
  if (pPin != nullptr) {
    return pPin;
  }

  pPin = new IdbPin();
  pPin->set_pin_name(pin_name);
  _pin_list.emplace_back(pPin);
  update_pin_ref_index(pPin);

  return pPin;
}

IdbPin* IdbPins::add_pin_ref_unique(IdbPin* pin)
{
  if (pin == nullptr) {
    return nullptr;
  }

  IdbPin* existed_pin = find_pin(pin);
  if (existed_pin != nullptr) {
    return existed_pin;
  }

  _pin_list.emplace_back(pin);
  update_pin_ref_index(pin);
  return pin;
}

void IdbPins::add_pin_refs_unique(const std::vector<IdbPin*>& pins)
{
  _pin_list.reserve(_pin_list.size() + pins.size());
  for (auto* pin : pins) {
    add_pin_ref_unique(pin);
  }
}

void IdbPins::update_pin_ref_index(IdbPin* pin)
{
  if (_pin_ref_index != nullptr) {
    if (pin != nullptr && !_pin_list.empty()) {
      (*_pin_ref_index)[pin] = _pin_list.size() - 1;
    }
    return;
  }

  if (_pin_list.size() <= kPinRefIndexThreshold) {
    return;
  }

  _pin_ref_index = std::make_unique<std::unordered_map<IdbPin*, size_t>>();
  _pin_ref_index->reserve(_pin_list.size());
  for (size_t index = 0; index < _pin_list.size(); ++index) {
    if (_pin_list[index] != nullptr) {
      (*_pin_ref_index)[_pin_list[index]] = index;
    }
  }
}
/**
 * check if same pin exist and remove it
 */
void IdbPins::checkPins()
{
  std::set<std::string> pin_name_set;
  for (auto it = _pin_list.begin(); it != _pin_list.end();) {
    size_t pin_num = pin_name_set.size();
    auto pin = *it;
    std::string name = pin->get_pin_name();
    if (pin->get_instance() != nullptr) {
      name = pin->get_instance()->get_name() + "/" + name;
    }
    pin_name_set.insert(name);
    /// if has same instance+pin
    if (pin_name_set.size() == pin_num) {
      it = _pin_list.erase(it);
      continue;
    }

    it++;
  }
  _pin_ref_index.reset();
}

void IdbPins::reset()
{
  for (auto* pin : _pin_list) {
    if (pin != nullptr) {
      delete pin;
      pin = nullptr;
    }
  }
  _pin_list.clear();
  std::vector<IdbPin*>().swap(_pin_list);
  _pin_ref_index.reset();
}

void IdbPins::remove_pin(IdbPin* pin_remove)
{
  if (pin_remove != nullptr) {
    pin_remove->remove_net();
  }

  erase_pin_ref(pin_remove);
}

bool IdbPins::erase_pin_ref(IdbPin* pin_remove)
{
  if (pin_remove == nullptr) {
    return false;
  }

  if (_pin_ref_index != nullptr) {
    auto map_it = _pin_ref_index->find(pin_remove);
    if (map_it != _pin_ref_index->end()) {
      const size_t idx = map_it->second;
      if (idx < _pin_list.size() && _pin_list[idx] == pin_remove) {
        const size_t last = _pin_list.size() - 1;
        if (idx != last) {
          IdbPin* moved = _pin_list[last];
          _pin_list[idx] = moved;
          if (moved != nullptr) {
            (*_pin_ref_index)[moved] = idx;
          }
        }
        _pin_list.pop_back();
        _pin_ref_index->erase(map_it);
        return true;
      }
      _pin_ref_index.reset();
    } else if (_pin_ref_index->size() == _pin_list.size()) {
      return false;
    } else {
      _pin_ref_index.reset();
    }
  }

  auto it = std::find(_pin_list.begin(), _pin_list.end(), pin_remove);
  if (it == _pin_list.end()) {
    return false;
  }

  _pin_list.erase(it);
  return true;
}

void IdbPins::clear_pin_refs()
{
  _pin_list.clear();
  _pin_ref_index.reset();
}

bool IdbPins::delete_pin(IdbPin* pin_remove)
{
  if (!erase_pin_ref(pin_remove)) {
    return false;
  }

  delete pin_remove;
  return true;
}

int32_t IdbPins::getIOPortWidth()
{
  int32_t width = 0;
  for (auto it = _pin_list.begin(); it != _pin_list.end(); it++) {
    IdbPin* pin = *it;
    for (IdbLayerShape* layer_shape : pin->get_port_box_list()) {
      for (IdbRect* rect : layer_shape->get_rect_list()) {
        int32_t port_width = rect->get_min_length();
        width = std::max(width, port_width);
      }
    }
  }
  return width;
}
}  // namespace idb

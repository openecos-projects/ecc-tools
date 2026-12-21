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
 * @file		IdbNet.h
 * @date		25/05/2021
 * @version		0.1
 * @description


        Defines netlist connectivity and regular-routes for nets containing regular pins
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
#include "IdbNet.h"

#include <algorithm>

#include "IdbInstance.h"
#include "utility/logger/Logger.hpp"

namespace idb {

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

struct IdbNet::SpecialData
{
  std::string rule_name;
  IdbSpecialWireList wires;
  std::vector<std::string> pin_patterns;
};

IdbNet::SpecialData& IdbNet::ensure_special()
{
  if (!_special) {
    _special = std::make_unique<SpecialData>();
  }
  return *_special;
}

const std::string& IdbNet::get_non_default_rule_name() const
{
  static const std::string empty;
  return _special ? _special->rule_name : empty;
}

void IdbNet::set_non_default_rule_name(const std::string& name)
{
  if (_special || !name.empty()) {
    ensure_special().rule_name = name;
  }
}

IdbSpecialWireList* IdbNet::get_special_wire_list()
{
  return &ensure_special().wires;
}

const IdbSpecialWireList* IdbNet::get_special_wire_list() const
{
  static const IdbSpecialWireList empty;
  return _special ? &_special->wires : &empty;
}

void IdbNet::clear_special_wire_list()
{
  if (_special) {
    _special->wires.reset();
  }
}

const std::vector<std::string>& IdbNet::get_special_pin_patterns() const
{
  static const std::vector<std::string> empty;
  return _special ? _special->pin_patterns : empty;
}

void IdbNet::clear_special_pin_patterns()
{
  if (_special) {
    _special->pin_patterns.clear();
  }
}

IdbNet::IdbNet()
{
  _net_name = "";
  _xtalk = 0;
  _connect_type = IdbConnectType::kNone;
  _source_type = IdbInstanceType::kNone;
  _weight = 0;

  _fix_bump = false;
  _frequency = -1;
  _instance_pin_list = new IdbPins();
  _instance_list = new IdbInstanceList();
}

IdbNet::~IdbNet()
{
  delete _instance_pin_list;
  _instance_list->reset(false);
  delete _instance_list;
}

IdbPins* IdbNet::get_io_pins()
{
  if (!_io_pin_list) {
    _io_pin_list = std::make_unique<IdbPins>();
  }
  return _io_pin_list.get();
}

const std::vector<IdbPin*>& IdbNet::io_pins() const
{
  static const std::vector<IdbPin*> empty;
  return _io_pin_list ? _io_pin_list->get_pin_list() : empty;
}

IdbRegularWireList* IdbNet::get_wire_list()
{
  if (!_wire_list) {
    _wire_list = std::make_unique<IdbRegularWireList>(this);
  }
  return _wire_list.get();
}

const std::vector<IdbRegularWire*>& IdbNet::wires() const
{
  static const std::vector<IdbRegularWire*> empty;
  return _wire_list ? _wire_list->get_wire_list() : empty;
}

void IdbNet::clear_wire_list()
{
  if (_wire_list) {
    _wire_list->clear();
  }
}

void IdbNet::set_net_name(string name)
{
  assert(!name.empty());
  if (_owner == nullptr) {
    _net_name = std::move(name);
  } else {
    _owner->rename_net(this, std::move(name));
  }
}

void IdbNet::set_original_net_name(string name)
{
  _original_net_name = name.empty() ? nullptr : std::make_unique<std::string>(std::move(name));
}

void IdbNet::set_connect_type(string type)
{
  set_connect_type(IdbEnum::GetInstance()->get_connect_property()->get_type(type));
}

void IdbNet::set_source_type(string type)
{
  _source_type = IdbEnum::GetInstance()->get_instance_property()->get_type(type);
}

void IdbNet::set_average_coordinate(IdbCoordinate<int32_t>* average_coordinate)
{
  if (average_coordinate == &_average_coordinate) {
    return;
  }
  std::unique_ptr<IdbCoordinate<int32_t>> coordinate(average_coordinate);
  _has_average_coordinate = coordinate != nullptr;
  if (coordinate) {
    _average_coordinate = *coordinate;
  }
}

// If pin's direction is OUTPUT, the pin is a driven pin
// If pin's direction is INOUT(Generally IO Pin), the driven pin depends on the first connected pin's direction
// case 1 : pin1[OUTPUT], Pin2[INPUT], pin3[INPUT]... : driven pin = pin1

// to be discuss
// case 2 : pin1[INOUT], pin2[OUT]                    : driven pin = pin2 ?? Not sure if the situation is exist???
// case 3 : pin1[INOUT], {pin2[INOUT]<--Instance-->pin3[OUTPUT]}, pin4[INPUT]...  : driven pin = pin1
//          ------------>---------------------------------------->--------------
// case 4 : pin1[INOUT], {pin2[INOUT]<--Instance-->pin3[INPUT]}, pin4[OUTPUT]...  : driven pin = pin2
//          ------------<----------------------------------------<--------------
//          both pin1 & pin2 are INOUT direction, the direction depends on direction of pin3 which is in the same
//          instance
// IdbPin* IdbNet::findDrivingPin()
IdbPin* IdbNet::get_driving_pin()
{
  /// 1st step : check if exist instance output pin, if existed, it is driving pin
  for (IdbPin* pin : _instance_pin_list->get_pin_list()) {
    if (pin != nullptr && pin->get_term() != nullptr
        && (pin->get_term()->get_direction() == IdbConnectDirection::kOutput
            || pin->get_term()->get_direction() == IdbConnectDirection::kOutputTriState)) {
      return pin;
    }
  }

  /// 2nd step : if instance output pin not exist, find io pin with input direction
  for (IdbPin* io_pin : io_pins()) {
    // case 2
    if (io_pin != nullptr && io_pin->get_term() != nullptr && io_pin->get_term()->get_direction() == IdbConnectDirection::kInput) {
      return io_pin;
    }
  }

  /// 3nd step, if io input pin not exist, find io pin with inout direction
  for (IdbPin* io_pin : io_pins()) {
    // case 2
    if (io_pin != nullptr && io_pin->get_term() != nullptr && io_pin->get_term()->get_direction() == IdbConnectDirection::kInOut) {
      return io_pin;
    }
  }
  //     // case 3 or case 4
  // IdbInstance* instance      = instance_pin->get_instance();
  // IdbPins* instance_pin_list = instance->get_pin_list();
  // for (IdbPin* pin : instance_pin_list->get_pin_list()) {
  //   if (pin->get_pin_name() != instance_pin->get_pin_name()) {
  //     return pin->get_term()->get_direction() == IdbConnectDirection::kOutput ? _io_pin : instance_pin;
  //   }
  //   }

  // 临时修复，可能会有问题，zzs
  if (!io_pins().empty()) {
    return io_pins().front();
  }
  if (!_instance_pin_list->get_pin_list().empty()) {
    return _instance_pin_list->get_pin_list().front();
  }

  ECCLOG.warn(ecc::Loc::current(), "Error : No driver pin exist...");
  return nullptr;
}

vector<IdbPin*> IdbNet::get_load_pins()
{
  vector<IdbPin*> pin_list;

  auto* driver_pin = get_driving_pin();

  std::copy(io_pins().begin(), io_pins().end(), std::back_inserter(pin_list));
  std::copy(_instance_pin_list->get_pin_list().begin(), _instance_pin_list->get_pin_list().end(), std::back_inserter(pin_list));

  pin_list.erase(std::remove(pin_list.begin(), pin_list.end(), driver_pin), pin_list.end());

  return pin_list;
}

IdbRect* IdbNet::get_bounding_box()
{
  set_bounding_box();
  return IdbObject::get_bounding_box();
}

void IdbNet::add_special_pin_pattern(const std::string& pattern)
{
  auto& patterns = ensure_special().pin_patterns;
  if (std::find(patterns.begin(), patterns.end(), pattern) == patterns.end()) {
    patterns.push_back(pattern);
  }
}

void IdbRoutingGeometry::add_shape(IdbLayerShape& shape)
{
  if (auto* layer = shape.get_layer()) {
    for (auto* rect : shape.get_rect_list()) {
      _rectangles.emplace_back(layer, *rect);
    }
  }
}

void IdbRoutingGeometry::add_via(IdbVia* via)
{
  if (via) {
    auto bottom = via->get_bottom_layer_shape();
    auto top = via->get_top_layer_shape();
    add_shape(bottom);
    add_shape(top);
  }
}

IdbRoutingGeometry::IdbRoutingGeometry(IdbPin* pin)
{
  for (auto* shape : pin->get_port_box_list()) {
    if (shape) {
      add_shape(*shape);
    }
  }
}

IdbRoutingGeometry::IdbRoutingGeometry(IdbRegularWireSegment* segment)
{
  auto* layer = segment->get_layer();
  if (segment->is_wire() && dynamic_cast<IdbLayerRouting*>(layer)) {
    segment->for_each_wire_rect([&](size_t, const IdbRect& rect) { _rectangles.emplace_back(layer, rect); });
  }
  if (layer && segment->is_rect() && segment->get_delta_rect()) {
    _rectangles.emplace_back(layer, segment->get_segment_rect());
  }
  for (auto* via : segment->get_via_list()) {
    add_via(via);
  }
}

IdbRoutingGeometry::IdbRoutingGeometry(IdbSpecialWireSegment* segment, bool include_vias)
{
  if (auto* layer = segment->get_layer()) {
    for (const auto& rect : segment->get_metal_rects()) {
      _rectangles.emplace_back(layer, rect);
    }
  }
  if (include_vias) {
    for (auto* via : segment->get_via_list()) {
      add_via(via);
    }
  }
}

std::vector<IdbRoutingGeometry> IdbNet::get_routing_nodes() const
{
  std::vector<IdbRoutingGeometry> nodes;
  nodes.reserve(get_segment_num());
  for_each_segment([&](auto* segment) {
    if constexpr (std::is_same_v<decltype(segment), IdbSpecialWireSegment*>) {
      if (segment->get_via_list().size() > 1) {
        if (segment->is_wire() || segment->is_rect()) {
          nodes.emplace_back(segment, false);
        }
        for (auto* via : segment->get_via_list()) {
          nodes.emplace_back(via);
        }
        return;
      }
    }
    nodes.emplace_back(segment);
  });
  return nodes;
}

bool IdbRoutingGeometry::intersects(const IdbRoutingGeometry& other) const
{
  for (const auto& [layer, box] : _rectangles) {
    for (const auto& [other_layer, rect] : other._rectangles) {
      if (layer == other_layer && box.get_low_x() <= rect.get_high_x() && box.get_high_x() >= rect.get_low_x()
          && box.get_low_y() <= rect.get_high_y() && box.get_high_y() >= rect.get_low_y()) {
        return true;
      }
    }
  }
  return false;
}

bool IdbNet::set_bounding_box()
{
  int32_t min_lx = INT32_MAX;
  int32_t min_ly = INT32_MAX;
  int32_t max_ux = INT32_MIN;
  int32_t max_uy = INT32_MIN;
  auto include = [&](int32_t x, int32_t y) {
    min_lx = std::min(min_lx, x);
    min_ly = std::min(min_ly, y);
    max_ux = std::max(max_ux, x);
    max_uy = std::max(max_uy, y);
  };
  for (auto* pins : {_io_pin_list.get(), _instance_pin_list}) {
    if (pins == nullptr) {
      continue;
    }
    for (auto* pin : pins->get_pin_list()) {
      if (auto* point = pin->get_average_coordinate()) {
        include(point->get_x(), point->get_y());
      }
    }
  }
  for_each_segment([&](auto* segment) {
    IdbRoutingGeometry geometry(segment);
    for (const auto& [layer, rect] : geometry.rectangles()) {
      include(rect.get_low_x(), rect.get_low_y());
      include(rect.get_high_x(), rect.get_high_y());
    }
  });
  if (min_lx == INT32_MAX) {
    return IdbObject::set_bounding_box(0, 0, 0, 0);
  }
  return IdbObject::set_bounding_box(min_lx, min_ly, max_ux, max_uy);
}

bool IdbNet::has_io_pin(IdbPin* io_pin)
{
  return _io_pin_list != nullptr && _io_pin_list->contains(io_pin);
}

bool IdbNet::has_instance_pin(IdbPin* inst_pin)
{
  return _instance_pin_list != nullptr && _instance_pin_list->contains(inst_pin);
}

bool IdbNet::has_instance(IdbInstance* instance)
{
  return _instance_list != nullptr && _instance_list->contains(instance);
}

IdbPin* IdbNet::add_io_pin_unique(IdbPin* io_pin)
{
  if (io_pin == nullptr) {
    return nullptr;
  }

  return get_io_pins()->add_pin_ref_unique(io_pin);
}

IdbPin* IdbNet::add_instance_pin_unique(IdbPin* inst_pin)
{
  if (_instance_pin_list == nullptr || inst_pin == nullptr) {
    return nullptr;
  }

  return _instance_pin_list->add_pin_ref_unique(inst_pin);
}

bool IdbNet::erase_pin_ref(IdbPin* pin)
{
  bool erased = false;
  if (_io_pin_list != nullptr) {
    erased |= _io_pin_list->erase_pin_ref(pin);
  }
  if (_instance_pin_list != nullptr) {
    erased |= _instance_pin_list->erase_pin_ref(pin);
  }

  return erased;
}

bool IdbNet::erase_instance_ref(IdbInstance* instance)
{
  if (_instance_list == nullptr || instance == nullptr) {
    return false;
  }

  return _instance_list->erase_instance_ref(instance);
}

void IdbNet::remove_pin(IdbPin* pin)
{
  erase_pin_ref(pin);
  if (pin != nullptr && pin->get_net() == this) {
    pin->remove_net();
  }
}

void IdbNet::remove_segment(IdbRegularWireSegment* seg_del)
{
  for (auto* wire : wires()) {
    if (wire->delete_seg(seg_del)) {
      return;
    }
  }
}

bool IdbNet::checkConnection()
{
  const size_t pins = get_pin_number();
  if (pins < 2 || !get_segment_num()) {
    return false;
  }
  std::vector<IdbRoutingGeometry> nodes;
  for (auto* list : {_instance_pin_list, _io_pin_list.get()}) {
    if (list == nullptr) {
      continue;
    }
    for (auto* pin : list->get_pin_list()) {
      nodes.emplace_back(pin);
    }
  }
  for (auto& node : get_routing_nodes()) {
    nodes.push_back(std::move(node));
  }
  std::vector<bool> visited(nodes.size());
  std::vector<size_t> queue{0};
  visited[0] = true;
  size_t connected = 1;
  for (size_t i = 0; i < queue.size(); ++i) {
    const auto current = queue[i];
    for (size_t j = current < pins ? pins : 0; j < nodes.size(); ++j) {
      if (!visited[j] && nodes[current].intersects(nodes[j])) {
        visited[j] = true;
        queue.push_back(j);
        if (j < pins && ++connected == pins) {
          return true;
        }
      }
    }
  }
  return false;
}

uint64_t IdbNet::get_segment_num() const
{
  uint64_t count = 0;
  for (auto* wire : wires()) {
    count += wire->get_num();
  }
  for (auto* wire : special_wires()) {
    count += wire->get_num();
  }
  return count;
}

uint64_t IdbNet::get_segment_wire_num() const
{
  uint64_t count = 0;
  for_each_segment([&](auto* segment) { count += segment->is_wire(); });
  return count;
}

uint64_t IdbNet::get_patch_num() const
{
  uint64_t count = 0;
  for_each_segment([&](auto* segment) { count += segment->is_rect(); });
  return count;
}

uint IdbNet::get_via_num() const
{
  uint count = 0;
  for (auto* wire : wires()) {
    count += wire->get_via_num();
  }
  for (auto* wire : special_wires()) {
    count += wire->get_via_num();
  }
  return count;
}

uint64_t IdbNet::wireLength()
{
  uint64_t length = _wire_list ? _wire_list->wireLength() : 0;
  for (auto* wire : special_wires()) {
    for (auto* segment : wire->segments()) {
      length += segment->length();
    }
  }
  return length;
}

uint64_t IdbNet::get_via_number()
{
  uint64_t number = 0;
  for (auto wire : wires()) {
    for (auto segment : wire->get_segment_list()) {
      number += segment->get_via_list().size();
    }
  }
  for (auto* wire : special_wires()) {
    number += wire->get_via_num();
  }
  return number;
}

void IdbNet::mergeWireSegments()
{
  if (_wire_list == nullptr) {
    return;
  }

  auto split_segment = [](IdbRegularWireSegment* segment, bool keep_via) -> IdbRegularWireSegment* {
    if (segment == nullptr) {
      return nullptr;
    }

    if (keep_via) {
      if (!segment->get_via_list().empty()) {
        auto* coordinate = segment->get_via_list().front()->get_coordinate();
        if (coordinate != nullptr) {
          const int32_t x = coordinate->get_x();
          const int32_t y = coordinate->get_y();
          segment->clearPoints();
          segment->add_point(x, y);
        }
      }
      return nullptr;
    }

    IdbRegularWireSegment* via_seg = new IdbRegularWireSegment();
    via_seg->set_layer_status(true);
    via_seg->set_layer_name(segment->get_layer_name());
    via_seg->set_layer(segment->get_layer());
    via_seg->set_via_list(segment->take_via_list());
    via_seg->set_is_via(true);
    if (!via_seg->get_via_list().empty()) {
      auto* coordinate = via_seg->get_via_list().front()->get_coordinate();
      if (coordinate != nullptr) {
        via_seg->add_point(coordinate->get_x(), coordinate->get_y());
      }
    }
    segment->set_is_via(false);
    return via_seg;
  };

  auto merge = [&](std::map<int, std::vector<IdbRegularWireSegment*>>& segment_map,
                   bool b_horizontal) -> std::pair<std::vector<IdbRegularWireSegment*>, std::vector<IdbRegularWireSegment*>> {
    std::vector<IdbRegularWireSegment*> new_segments;
    std::vector<IdbRegularWireSegment*> delete_segments;

    for (auto& [coordinate, segments] : segment_map) {
      if (segments.size() < 2) {
        continue;
      }

      std::sort(segments.begin(), segments.end(), [&](IdbRegularWireSegment* a, IdbRegularWireSegment* b) {
        return b_horizontal ? a->get_point_start()->get_x() < b->get_point_start()->get_x()
                            : a->get_point_start()->get_y() < b->get_point_start()->get_y();
      });

      auto it_1 = segments.begin();
      auto it_2 = segments.begin() + 1;
      for (; it_2 != segments.end(); it_2++) {
        auto coord_1_begin = b_horizontal ? (*it_1)->get_point_start()->get_x() : (*it_1)->get_point_start()->get_y();
        auto coord_1_end = b_horizontal ? (*it_1)->get_point_second()->get_x() : (*it_1)->get_point_second()->get_y();
        auto coord_2_begin = b_horizontal ? (*it_2)->get_point_start()->get_x() : (*it_2)->get_point_start()->get_y();
        auto coord_2_end = b_horizontal ? (*it_2)->get_point_second()->get_x() : (*it_2)->get_point_second()->get_y();
        if (coord_1_begin > coord_1_end) {
          std::swap(coord_1_begin, coord_1_end);
        }
        if (coord_2_begin > coord_2_end) {
          std::swap(coord_2_begin, coord_2_end);
        }

        if (coord_1_end >= coord_2_begin) {
          auto end_coord = std::max(coord_1_end, coord_2_end);
          b_horizontal ? (*it_1)->get_point_second()->set_x(end_coord) : (*it_1)->get_point_second()->set_y(end_coord);

          if ((*it_1)->is_via()) {
            IdbRegularWireSegment* via_seg = split_segment((*it_1), false);
            if (via_seg != nullptr) {
              new_segments.push_back(via_seg);
            }
          }

          if ((*it_2)->is_via()) {
            split_segment((*it_2), true);
          } else {
            delete_segments.push_back((*it_2));
          }
        } else {
          it_1 = it_2;
        }
      }
    }

    return std::make_pair(new_segments, delete_segments);
  };

  auto update_net = [&](std::vector<IdbRegularWireSegment*>& new_segments, std::vector<IdbRegularWireSegment*>& delete_segments) {
    for (auto* del_seg : delete_segments) {
      remove_segment(del_seg);
    }

    if (!new_segments.empty()) {
      if (_wire_list->get_wire_list().empty()) {
        _wire_list->add_wire();
      }
      for (auto* segment : new_segments) {
        _wire_list->find_wire(0)->add_segment(segment);
      }
    }
  };

  struct LayerData
  {
    std::map<int, std::vector<IdbRegularWireSegment*>> horizontal_map;
    std::map<int, std::vector<IdbRegularWireSegment*>> vertical_map;
  };
  std::map<int, LayerData> layer_map;

  for (auto* wire : wires()) {
    if (wire == nullptr) {
      continue;
    }
    for (auto* segment : wire->get_segment_list()) {
      if (segment == nullptr || segment->get_layer() == nullptr || segment->get_point_number() != _POINT_MAX_) {
        continue;
      }

      // Merging across a rule boundary or flush point would change the metal.
      if (segment->get_mask() || segment->is_taper() || !segment->get_taper_rule_name().empty()
          || segment->get_point_ext(segment->get_point_start()) || segment->get_point_ext(segment->get_point_second())) {
        continue;
      }
      auto& layer_data = layer_map[segment->get_layer()->get_order()];
      auto* point_start = segment->get_point_start();
      auto* point_second = segment->get_point_second();
      if (point_start == nullptr || point_second == nullptr) {
        continue;
      }

      if (point_start->get_y() == point_second->get_y()) {
        layer_data.horizontal_map[point_start->get_y()].emplace_back(segment);
      } else {
        layer_data.vertical_map[point_start->get_x()].emplace_back(segment);
      }
    }
  }

  for (auto& [layer_id, layer_data] : layer_map) {
    auto [new_segs_h, del_segs_h] = merge(layer_data.horizontal_map, true);
    auto [new_segs_v, del_segs_v] = merge(layer_data.vertical_map, false);
    update_net(new_segs_h, del_segs_h);
    update_net(new_segs_v, del_segs_v);
  }
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
const IdbNonDefaultRule* IdbNet::find_non_default_rule(const std::string& name) const
{
  return _owner && !name.empty() ? _owner->find_non_default_rule(name) : nullptr;
}

const IdbNonDefaultRule* IdbNetList::find_non_default_rule(const std::string& name) const
{
  if (auto it = _non_default_rules.find(name); it != _non_default_rules.end()) {
    return &it->second;
  }
  if (_lef_rules) {
    if (auto it = _lef_rules->find(name); it != _lef_rules->end()) {
      return &it->second;
    }
  }
  return nullptr;
}

IdbNetList::IdbNetList()
{
}

IdbNetList::~IdbNetList()
{
  _net_map.clear();
  for (auto& net : _net_list) {
    if (net != nullptr) {
      delete net;
      net = nullptr;
    }
  }

  _net_list.clear();
}

IdbNet* IdbNetList::find_net(std::string_view name)
{
  //   for (IdbNet* net : _net_list) {
  //     if (net->get_net_name() == name) {
  //       return net;
  //     }
  //   }

  //   return nullptr;
  auto net_pair = _net_map.find(name);
  if (net_pair != _net_map.end()) {
    return net_pair->second;
  }

  return nullptr;
}

IdbNet* IdbNetList::find_net(size_t index)
{
  if (_net_list.size() > index) {
    return _net_list.at(index);
  }

  return nullptr;
}

bool IdbNetList::rename_net(IdbNet* net, string new_name)
{
  if (net == nullptr || new_name.empty()) {
    return false;
  }

  if (find_net(new_name) != nullptr && find_net(new_name) != net) {
    return false;
  }

  const string old_name = net->get_net_name();
  if (!old_name.empty()) {
    auto map_iter = _net_map.find(old_name);
    if (map_iter != _net_map.end() && map_iter->second == net) {
      _net_map.erase(map_iter);
    }
  }

  net->_net_name = std::move(new_name);
  _net_map[net->get_net_name_ref()] = net;

  return true;
}

IdbNet* IdbNetList::add_net(IdbNet* net)
{
  IdbNet* pNet = net;
  if (pNet == nullptr) {
    pNet = new IdbNet();
  }

  if (!pNet->get_net_name().empty()) {
    IdbNet* existed_net = find_net(pNet->get_net_name());
    if (existed_net != nullptr) {
      return existed_net;
    }
  }

  pNet->set_id(_mutex_index++);
  pNet->_owner = this;
  _net_list.emplace_back(pNet);
  if (!pNet->get_net_name().empty()) {
    _net_map[pNet->get_net_name_ref()] = pNet;
  }

  return pNet;
}

IdbNet* IdbNetList::add_net(string name, IdbConnectType type)
{
  IdbNet* existed_net = find_net(name);
  if (existed_net != nullptr) {
    return existed_net;
  }

  IdbNet* pNet = new IdbNet();
  pNet->set_id(_mutex_index++);
  pNet->set_net_name(name);
  pNet->set_connect_type(type);
  _net_map[pNet->get_net_name_ref()] = pNet;
  pNet->_owner = this;
  _net_list.emplace_back(pNet);

  return pNet;
}

/**
 * @Brief : remove net in net list
 * @param  name
 * @return true
 * @return false
 */
bool IdbNetList::remove_net(string name)
{
  /// remove net from net map
  auto it_map = _net_map.find(name);
  if (it_map != _net_map.end()) {
    it_map = _net_map.erase(it_map);
  }

  /// remove net from netlist
  auto it = std::find_if(_net_list.begin(), _net_list.end(), [name](auto net) { return name == net->get_net_name(); });
  if (it == _net_list.end()) {
    return false;
  }

  if (*it != nullptr) {
    std::vector<IdbPin*> pin_list;
    auto* net = *it;
    const auto& io_pins = net->io_pins();
    pin_list.insert(pin_list.end(), io_pins.begin(), io_pins.end());
    if (net->get_instance_pin_list() != nullptr) {
      auto& inst_pins = net->get_instance_pin_list()->get_pin_list();
      pin_list.insert(pin_list.end(), inst_pins.begin(), inst_pins.end());
    }

    for (auto* pin : pin_list) {
      if (pin != nullptr && pin->get_net() == net) {
        pin->remove_net();
      }
    }
  }

  /// delete net & release resource
  delete *it;
  *it = nullptr;
  _net_list.erase(it);

  return true;
}

/**
 * @Brief : remove all the wire in the net
 */
void IdbNetList::clear_wire_list()
{
  for (IdbNet* net : _net_list) {
    net->clear_wire_list();
  }
}

/**
 * @Brief : check the connection for all the nets
 * @return true
 * @return false
 */
bool IdbNetList::checkConnection()
{
  return std::all_of(_net_list.begin(), _net_list.end(),
                     [](auto* net) { return net && (net->is_pinless_special_net() || net->checkConnection()); });
}

uint64_t IdbNetList::maxFanout()
{
  uint64_t max_fanout = 0;
  for (auto net : _net_list) {
    if (net != nullptr) {
      max_fanout = std::max(max_fanout, static_cast<uint64_t>(net->get_load_pins().size()));
    }
  }
  return max_fanout;
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
IdbNetChecker::IdbNetChecker() = default;

bool IdbNetChecker::checkNetConnection(IdbNet* net)
{
  return net && net->checkConnection();
}

}  // namespace idb

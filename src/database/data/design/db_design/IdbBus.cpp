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
 * @file IdbBus.cpp
 * @author pengming
 * @brief
 * @version 0.1
 * @date 2022-09-15
 */
#include "IdbBus.h"

#include <algorithm>
#include <limits>

#include <cctype>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>

#include "IdbInstance.h"
#include "IdbNet.h"

#include "utility/logger/Logger.hpp"
namespace idb {

std::optional<IdbBus> IdbBus::parseBusObj(const std::string& name_str, const IdbBusBitChars* bus_bit_chars)
{
  if (bus_bit_chars == nullptr) {
    return std::nullopt;
  }
  auto name_index = parseBusName(name_str, *bus_bit_chars);
  if (not name_index) {
    return std::nullopt;
  }
  return IdbBus(name_index->first, name_index->second, name_index->second);
}

void IdbBus::updateRange(unsigned index)
{
  if (!_has_range) {
    _left = index;
    _right = index;
    _has_range = true;
    return;
  }
  _right = std::min(_right, index);
  _left = std::max(_left, index);
}
void IdbBus ::updateRange(const IdbBus& idb_bus_object)
{
  _right = std::min(_right, idb_bus_object._right);
  _left = std::max(_left, idb_bus_object._left);
}

IdbNet* IdbBus ::getNet(unsigned index)
{
  if (index >= _nets.size()) {
    return nullptr;
  }
  return _nets[index];
}

std::optional<std::reference_wrapper<IdbBus>> IdbBusList::findBus(const std::string& instance_name, const std::string& pin_name)
{
  return findBus(instance_name + "/" + pin_name);
}

// IdbBusList method
std::optional<std::reference_wrapper<IdbBus>> IdbBusList::findBus(const std::string& full_name)
{
  auto it = _bus_map.find(full_name);
  if (it == _bus_map.end()) {
    return std::nullopt;
  }
  return _bus_arr[it->second];
}

void IdbBusList::indexBusRef(size_t arr_index, IdbPin* pin)
{
  if (pin == nullptr) {
    return;
  }
  auto& indices = _pin_to_buses[pin];
  if (std::find(indices.begin(), indices.end(), arr_index) == indices.end()) {
    indices.push_back(arr_index);
  }
}

void IdbBusList::indexBusRef(size_t arr_index, IdbNet* net)
{
  if (net == nullptr) {
    return;
  }
  auto& indices = _net_to_buses[net];
  if (std::find(indices.begin(), indices.end(), arr_index) == indices.end()) {
    indices.push_back(arr_index);
  }
}

void IdbBusList::unindexBusRef(size_t arr_index, IdbPin* pin)
{
  if (pin == nullptr) {
    return;
  }
  auto it = _pin_to_buses.find(pin);
  if (it == _pin_to_buses.end()) {
    return;
  }
  auto& indices = it->second;
  indices.erase(std::remove(indices.begin(), indices.end(), arr_index), indices.end());
  if (indices.empty()) {
    _pin_to_buses.erase(it);
  }
}

void IdbBusList::unindexBusRef(size_t arr_index, IdbNet* net)
{
  if (net == nullptr) {
    return;
  }
  auto it = _net_to_buses.find(net);
  if (it == _net_to_buses.end()) {
    return;
  }
  auto& indices = it->second;
  indices.erase(std::remove(indices.begin(), indices.end(), arr_index), indices.end());
  if (indices.empty()) {
    _net_to_buses.erase(it);
  }
}

void IdbBusList::addBusObject(IdbBus&& idb_bus_object)
{
  auto it = _bus_map.find(idb_bus_object.get_name());
  if (it == _bus_map.end()) {
    size_t index = _bus_arr.size();
    _bus_map[idb_bus_object.get_name()] = index;
    _bus_arr.emplace_back(std::move(idb_bus_object));
    for (auto* pin : _bus_arr[index].getPins()) {
      indexBusRef(index, pin);
    }
    for (auto* net : _bus_arr[index].getNets()) {
      indexBusRef(index, net);
    }
  } else {
    _bus_arr[it->second].updateRange(idb_bus_object);
  }
}

// std::optional<std::pair<std::string, unsigned>> IdbBus::parseBusName(const std::string& name_str, const IdbBusBitChars& bus_bit_chars)
// {
//   /**
//    * @brief
//    * FSM to parse bus name.
//    * parse state:
//    *  read [bus_index], skip escaped busbitchars \[\]
//    */
//   if (!name_str.empty() && name_str.back() != bus_bit_chars.getRightDelimiter()) {
//     return std::nullopt;
//   }

//   enum ParseState
//   {
//     ordinary,
//     escape,
//     busBitChar
//   };
//   std::stringstream ss;
//   ParseState state = ordinary;
//   bool is_bus = false;
//   unsigned index = 0;
//   for (auto c : name_str) {
//     switch (state) {
//       case ordinary:
//         if (c == '\\') {
//           state = escape;
//         } else if (c == bus_bit_chars.getLeftDelimiter()) {
//           state = busBitChar;
//         } else {
//           ss << c;
//         }
//         break;
//       case escape:
//         state = ordinary;
//         ss << c;
//         break;
//       case busBitChar:
//         if (c == bus_bit_chars.getRightDelimiter()) {
//           state = ordinary;
//           is_bus = true;
//         } else {
//           index = index * 10 + (c - '0');
//         }
//         break;
//     }
//   }
//   if (state != ordinary || !is_bus) {
//     return std::nullopt;
//   }
//   return std::pair<std::string, unsigned>{ss.str(), index};
// }

std::optional<std::pair<std::string, unsigned>> IdbBus::parseBusName(std::string name_str, const IdbBusBitChars& bus_bit_chars)
{
  /**
   * @brief
   * FSM to parse bus name.
   * parse state:
   *  read [bus_index], skip escaped busbitchars \[\]
   */
  if (name_str.empty() || name_str.back() != bus_bit_chars.getRightDelimiter()) {
    return std::nullopt;
  }
  const size_t end_pos = name_str.size() - 1;
  size_t start_pos = std::string::npos;
  bool escaped = false;
  for (size_t i = 0; i < end_pos; ++i) {
    if (escaped) {
      escaped = false;
      continue;
    }
    if (name_str[i] == '\\') {
      escaped = true;
      continue;
    }
    if (name_str[i] == bus_bit_chars.getLeftDelimiter()) {
      start_pos = i;
    }
  }
  if (start_pos == std::string::npos || start_pos == 0) {
    return std::nullopt;
  }

  const std::string index_str = name_str.substr(start_pos + 1, end_pos - start_pos - 1);
  if (index_str.empty()
      || !std::all_of(index_str.begin(), index_str.end(), [](unsigned char character) { return std::isdigit(character) != 0; })) {
    return std::nullopt;
  }
  unsigned index = 0;
  try {
    size_t parsed = 0;
    const unsigned long value = std::stoul(index_str, &parsed);
    if (parsed != index_str.size() || value > std::numeric_limits<unsigned>::max()) {
      return std::nullopt;
    }
    index = static_cast<unsigned>(value);
  } catch (const std::invalid_argument&) {
    return std::nullopt;
  } catch (const std::out_of_range&) {
    return std::nullopt;
  }

  name_str.erase(start_pos);
  return std::pair<std::string, unsigned>{name_str, index};
}
void IdbBusList::addOrUpdate(const std::pair<std::string, unsigned>& info, const std::function<void(IdbBus&)>& setter)
{
  addOrUpdate(info.first, info.second, setter);
}

void IdbBusList::addOrUpdate(const std::string& name, unsigned index, const std::function<void(IdbBus&)>& setter)
{
  auto it = _bus_map.find(name);
  if (it == _bus_map.end()) {
    IdbBus bus(name, index, index);
    setter(bus);
    size_t arr_index = _bus_arr.size();
    _bus_arr.emplace_back(std::move(bus));
    _bus_map[name] = arr_index;
    for (auto* pin : _bus_arr[arr_index].getPins()) {
      indexBusRef(arr_index, pin);
    }
    for (auto* net : _bus_arr[arr_index].getNets()) {
      indexBusRef(arr_index, net);
    }
  } else {
    size_t arr_index = it->second;
    IdbBus& bus = _bus_arr[arr_index];
    IdbPin* prev_pin = bus.getPin(index);
    IdbNet* prev_net = bus.getNet(index);
    bus.updateRange(index);
    setter(bus);
    IdbPin* curr_pin = bus.getPin(index);
    IdbNet* curr_net = bus.getNet(index);
    if (prev_pin != curr_pin) {
      if (prev_pin != nullptr && std::find(bus.getPins().begin(), bus.getPins().end(), prev_pin) == bus.getPins().end()) {
        unindexBusRef(arr_index, prev_pin);
      }
      indexBusRef(arr_index, curr_pin);
    }
    if (prev_net != curr_net) {
      if (prev_net != nullptr && std::find(bus.getNets().begin(), bus.getNets().end(), prev_net) == bus.getNets().end()) {
        unindexBusRef(arr_index, prev_net);
      }
      indexBusRef(arr_index, curr_net);
    }
  }
}

void IdbBusList::removePinRef(IdbPin* pin, const IdbBusBitChars* bus_bit_chars)
{
  if (pin == nullptr || _bus_arr.empty()) {
    return;
  }
  auto it = _pin_to_buses.find(pin);
  if (it != _pin_to_buses.end()) {
    const std::vector<size_t> bus_indices = std::move(it->second);
    _pin_to_buses.erase(it);
    for (size_t arr_index : bus_indices) {
      if (arr_index < _bus_arr.size()) {
        _bus_arr[arr_index].removePin(pin);
      }
    }
    return;
  }
  if (bus_bit_chars != nullptr) {
    if (auto info = IdbBus::parseBusName(pin->get_pin_name(), *bus_bit_chars)) {
      std::string key = info->first;
      if (auto* inst = pin->get_instance(); inst != nullptr && !inst->get_name().empty()) {
        key.insert(0, inst->get_name() + "/");
      }
      if (auto bus_it = _bus_map.find(key); bus_it != _bus_map.end() && bus_it->second < _bus_arr.size()) {
        _bus_arr[bus_it->second].removePin(pin);
      }
    }
  }
}

void IdbBusList::removeNetRef(IdbNet* net, const IdbBusBitChars* bus_bit_chars)
{
  if (net == nullptr || _bus_arr.empty()) {
    return;
  }
  auto it = _net_to_buses.find(net);
  if (it != _net_to_buses.end()) {
    const std::vector<size_t> bus_indices = std::move(it->second);
    _net_to_buses.erase(it);
    for (size_t arr_index : bus_indices) {
      if (arr_index < _bus_arr.size()) {
        _bus_arr[arr_index].removeNet(net);
      }
    }
    return;
  }
  if (bus_bit_chars != nullptr) {
    if (auto info = IdbBus::parseBusName(net->get_net_name(), *bus_bit_chars)) {
      if (auto bus_it = _bus_map.find(info->first); bus_it != _bus_map.end() && bus_it->second < _bus_arr.size()) {
        _bus_arr[bus_it->second].removeNet(net);
      }
    }
  }
}

bool IdbBus::removePin(IdbPin* pin)
{
  if (pin == nullptr) {
    return false;
  }
  bool removed = false;
  for (auto*& slot : _pins) {
    if (slot == pin) {
      slot = nullptr;
      removed = true;
    }
  }
  if (removed) {
    while (!_pins.empty() && _pins.back() == nullptr) {
      _pins.pop_back();
    }
  }
  return removed;
}

bool IdbBus::removeNet(IdbNet* net)
{
  if (net == nullptr) {
    return false;
  }
  bool removed = false;
  for (auto*& slot : _nets) {
    if (slot == net) {
      slot = nullptr;
      removed = true;
    }
  }
  if (removed) {
    while (!_nets.empty() && _nets.back() == nullptr) {
      _nets.pop_back();
    }
  }
  return removed;
}

void IdbBus::addPin(IdbPin* pin, unsigned index)
{
  if (_pins.size() <= index) {
    // resize: if capacity*2 < new_size, capacity will be set as new_size,
    // otherwise capacity will be doubled.
    _pins.resize(index + 1, nullptr);
  }
  _pins[index] = pin;
}

void IdbBus::addPin(IdbPin* pin)
{
  auto info = parseBusName(pin->get_pin_name(), IdbBusBitChars{});
  assert(info);
  unsigned index = info.value().second;
  addPin(pin, index);
}

void IdbBus::addNet(IdbNet* net, unsigned index)
{
  if (_nets.size() <= index) {
    _nets.resize(index + 1, nullptr);
  }
  _nets[index] = net;
}

void IdbBus::addNet(IdbNet* net)
{
  auto info = parseBusName(net->get_net_name(), IdbBusBitChars{});
  assert(info);
  unsigned index = info.value().second;
  addNet(net, index);
}

}  // namespace idb

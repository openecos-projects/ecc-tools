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
/**
 * @project		iDB
 * @file		IdbNet.h
 * @date		25/05/2021
 * @version		0.1
 * @description


        Describe Nets information.

NETS numNets ;
  [– { netName
      [ ( {compName pinName | PIN pinName} [+ SYNTHESIZED] ) ] ...
    | MUSTJOIN ( compName pinName ) }
    [+ SHIELDNET shieldNetName ] ...
    [+ VPIN vpinName [LAYER layerName] pt pt
      [PLACED pt orient | FIXED pt orient | COVER pt orient] ] ...
    [+ SUBNET subnetName
      [ ( {compName pinName | PIN pinName | VPIN vpinName} ) ] ...
      [NONDEFAULTRULE rulename]
      [regularWiring] ...] ...
    [+ XTALK class]
    [+ NONDEFAULTRULE ruleName]
    [regularWiring] ...
    [+ SOURCE {DIST | NETLIST | TEST | TIMING | USER}]
    [+ FIXEDBUMP]
    [+ FREQUENCY frequency]
    [+ ORIGINAL netName]
    [+ USE {ANALOG | CLOCK | GROUND | POWER | RESET | SCAN | SIGNAL | TIEOFF}]
    [+ PATTERN {BALANCED | STEINER | TRUNK | WIREDLOGIC}]
    [+ ESTCAP wireCapacitance]
    [+ WEIGHT weight]
    [+ PROPERTY {propName propVal} ...] ...
  ;] ...
END NETS
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include <cassert>
#include <iostream>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "../IdbEnum.h"
// #include "IdbInstance.h"
#include "../../../basic/geometry/IdbGeometry.h"
#include "../IdbObject.h"
#include "IdbPins.h"
#include "../IdbNonDefaultRule.h"
#include "IdbRegularWire.h"
#include "IdbSpecialWire.h"

namespace idb {

class IdbInstanceList;
class IdnInstance;
class IdbNetList;

// Metal rectangles on routing layers. Via enclosures connect the layers of one segment.
class IdbRoutingGeometry
{
 public:
  explicit IdbRoutingGeometry(IdbRegularWireSegment* segment);
  explicit IdbRoutingGeometry(IdbSpecialWireSegment* segment, bool include_vias = true);
  explicit IdbRoutingGeometry(IdbVia* via) { add_via(via); }
  explicit IdbRoutingGeometry(IdbPin* pin);
  bool intersects(const IdbRoutingGeometry& other) const;
  const auto& rectangles() const { return _rectangles; }

 private:
  void add_shape(IdbLayerShape& shape);
  void add_via(IdbVia* via);
  std::vector<std::pair<IdbLayer*, IdbRect>> _rectangles;
};

class IdbNet : public IdbObject
{
 public:
  IdbNet();
  ~IdbNet();

  const std::string& get_non_default_rule_name() const { return _non_default_rule_name; }
  void set_non_default_rule_name(const std::string& name) { _non_default_rule_name = name; }
  const IdbNonDefaultRule* find_non_default_rule(const std::string& name) const;
  const IdbNonDefaultRule* get_non_default_rule() const { return find_non_default_rule(_non_default_rule_name); }

  // getter
  const string& get_net_name() const { return _net_name; }
  // Preserve an omitted USE as kNone for copying and serialization. Only the
  // effective type of a SPECIALNETS entry defaults to SIGNAL.
  IdbConnectType get_declared_connect_type() const { return _connect_type; }
  IdbConnectType get_connect_type() const
  {
    return _connect_type == IdbConnectType::kNone && has_special_def_section() ? IdbConnectType::kSignal : _connect_type;
  }
  bool is_signal() const { return get_connect_type() == IdbConnectType::kSignal; }
  bool is_clock() { return _connect_type == IdbConnectType::kClock ? true : false; }
  bool is_pdn() const { return _connect_type == IdbConnectType::kPower || _connect_type == IdbConnectType::kGround; }
  bool is_power() { return _connect_type == IdbConnectType::kPower ? true : false; }
  bool is_ground() { return _connect_type == IdbConnectType::kGround ? true : false; }
  const IdbInstanceType get_source_type() { return _source_type; }
  const int32_t get_weight() { return _weight; }
  const string get_original_net_name() const { return _original_net_name ? *_original_net_name : string{}; }
  const int32_t get_xtalk() { return _xtalk; }
  const bool is_fix_bump() { return _fix_bump; }
  const double get_frequency() { return _frequency; }

  IdbCoordinate<int32_t>* get_average_coordinate() { return _has_average_coordinate ? &_average_coordinate : nullptr; }
  const string& get_net_name_ref() const { return _net_name; }

  IdbPins* get_io_pins();
  const std::vector<IdbPin*>& io_pins() const;
  bool has_io_pins() const { return !io_pins().empty(); }
  IdbPins* get_instance_pin_list() { return _instance_pin_list; }
  int32_t get_pin_number() const { return io_pins().size() + _instance_pin_list->get_pin_num(); }

  uint64_t get_segment_num() const;
  uint64_t get_segment_wire_num() const;
  uint64_t get_patch_num() const;
  uint get_via_num() const;

  template <class Visitor>
  void for_each_segment(Visitor&& visit) const
  {
    auto traverse = [&](const auto& wire_list) {
      for (auto* wire : wire_list) {
        for (auto* segment : wire->get_segment_list()) {
          visit(segment);
        }
      }
    };
    traverse(wires());
    traverse(_special_wire_list->get_wire_list());
  }

  // Separate array members are electrically independent until metal connects them.
  std::vector<IdbRoutingGeometry> get_routing_nodes() const;
  std::vector<IdbPin*> get_load_pins();  // tbd
  IdbInstanceList* get_instance_list() { return _instance_list; }
  IdbRegularWireList* get_wire_list();
  const std::vector<IdbRegularWire*>& wires() const;
  IdbSpecialWireList* get_special_wire_list() { return _special_wire_list; }
  const IdbSpecialWireList* get_special_wire_list() const { return _special_wire_list; }
  bool has_special_wires() const { return _special_wire_list->get_num() != 0; }
  void clear_special_wire_list() { _special_wire_list->reset(); }
  bool has_regular_def_section() const { return _has_regular_def_section; }
  bool has_special_def_section() const { return _has_special_def_section; }
  bool has_explicit_non_pg_special_use() const
  {
    return (has_special_def_section() || has_special_wires()) && _connect_type != IdbConnectType::kNone && !is_pdn();
  }
  // Special metal alone has no logical endpoints. Keep explicit NETS declarations
  // and unexpanded wildcard connections visible to connectivity checks.
  bool is_pinless_special_net() const
  {
    return has_special_def_section() && !has_regular_def_section() && _special_pin_patterns.empty() && get_pin_number() == 0;
  }
  void set_has_regular_def_section(bool value = true) { _has_regular_def_section = value; }
  void set_has_special_def_section(bool value = true) { _has_special_def_section = value; }
  const auto& get_special_pin_patterns() const { return _special_pin_patterns; }
  void clear_special_pin_patterns() { _special_pin_patterns.clear(); }
  void add_special_pin_pattern(const std::string& pattern);

  bool has_unmodeled_def_routing() const { return _has_unmodeled_def_routing; }

  IdbPin* get_driving_pin();

  IdbRect* get_bounding_box();
  // setter
  void set_net_name(string name);
  void set_connect_type(IdbConnectType type) { _connect_type = type; }
  void set_connect_type(string type);

  void set_source_type(string type);
  void set_weight(int32_t weight) { _weight = weight; }
  void set_original_net_name(string name);
  void set_xtalk(int32_t xtalk) { _xtalk = xtalk; }
  void set_fix_bump(bool fix_bump) { _fix_bump = fix_bump; }
  void set_frequency(double frequency) { _frequency = frequency; }
  void set_has_unmodeled_def_routing(bool routed = true) { _has_unmodeled_def_routing = routed; }

  void set_average_coordinate(IdbCoordinate<int32_t>* average_coordinate);
  void set_average_coordinate(IdbCoordinate<int32_t> average_coordinate)
  {
    _average_coordinate = average_coordinate;
    _has_average_coordinate = true;
  }

  bool has_io_pin(IdbPin* io_pin);
  bool has_instance_pin(IdbPin* inst_pin);
  bool has_instance(IdbInstance* instance);
  IdbPin* add_io_pin_unique(IdbPin* io_pin);
  IdbPin* add_instance_pin_unique(IdbPin* inst_pin);
  bool erase_pin_ref(IdbPin* pin);
  bool erase_instance_ref(IdbInstance* instance);
  void add_io_pin(IdbPin* io_pin) { add_io_pin_unique(io_pin); }
  //   void set_io_pin(IdbPin* io_pin) { _io_pin = io_pin; }
  void add_instance_pin(IdbPin* inst_pin) { add_instance_pin_unique(inst_pin); }
  bool set_bounding_box();

  // Delete
  void remove_pin(IdbPin* pin);
  void remove_segment(IdbRegularWireSegment* seg_del);

  // operator
  void clear_wire_list();
  void mergeWireSegments();
  bool checkConnection();
  uint64_t wireLength();
  uint64_t get_via_number();

 private:
  friend class IdbNetList;
  IdbNetList* _owner = nullptr;
  std::string _net_name;
  std::unique_ptr<std::string> _original_net_name;

  int32_t _weight;
  int32_t _xtalk;
  std::string _non_default_rule_name;
  IdbInstanceType _source_type;
  IdbConnectType _connect_type = IdbConnectType::kNone;
  bool _fix_bump;
  double _frequency;
  IdbCoordinate<int32_t> _average_coordinate;
  bool _has_average_coordinate = false;

  //------------------------tbd----------------
  // shiled Net
  // VPIN
  // SubNet
  // PATTERN
  // ESTCAP

  // PROPERTY

  std::unique_ptr<IdbPins> _io_pin_list;
  //   IdbPin* _io_pin;
  IdbPins* _instance_pin_list;
  IdbInstanceList* _instance_list;
  std::unique_ptr<IdbRegularWireList> _wire_list;
  IdbSpecialWireList* _special_wire_list;
  bool _has_regular_def_section = false;
  bool _has_special_def_section = false;
  std::vector<std::string> _special_pin_patterns;
  bool _has_unmodeled_def_routing = false;
};

class IdbNetList
{
 public:
  IdbNetList();
  ~IdbNetList();
  IdbNonDefaultRules& get_non_default_rules() { return _non_default_rules; }
  void set_lef_rules(const IdbNonDefaultRules* rules) { _lef_rules = rules; }
  const IdbNonDefaultRule* find_non_default_rule(const std::string& name) const;

  // getter
  std::vector<IdbNet*>& get_net_list() { return _net_list; }
  size_t get_num() { return _net_list.size(); }
  size_t get_num_signal()
  {
    size_t number = 0;
    for (IdbNet* net : _net_list) {
      if (net->is_signal() || net->get_connect_type() == IdbConnectType::kNone) {
        number++;
      }
    }
    return number;
  }
  size_t get_num_clock()
  {
    size_t number = 0;
    for (IdbNet* net : _net_list) {
      if (net->is_clock()) {
        number++;
      }
    }
    return number;
  }

  size_t get_num_pdn()
  {
    size_t number = 0;
    for (IdbNet* net : _net_list) {
      if (net->is_pdn()) {
        number++;
      }
    }
    return number;
  }
  uint64_t get_segment_num()
  {
    uint64_t number = 0;

    for (auto* net : _net_list) {
      number += net->get_segment_num();
    }

    return number;
  }

  uint64_t get_pin_num()
  {
    uint64_t number = 0;

    for (auto* net : _net_list) {
      number += net->get_pin_number();
    }

    return number;
  }

  uint64_t get_via_num()
  {
    uint64_t number = 0;

    for (auto* net : _net_list) {
      number += net->get_via_num();
    }

    return number;
  }

  uint64_t get_segment_wire_num()
  {
    uint64_t number = 0;

    for (auto* net : _net_list) {
      number += net->get_segment_wire_num();
    }

    return number;
  }

  uint64_t get_patch_num()
  {
    uint64_t number = 0;

    for (auto* net : _net_list) {
      number += net->get_patch_num();
    }

    return number;
  }

  IdbNet* find_net(std::string_view name);
  IdbNet* find_net(size_t index);
  bool contains(string name) { return find_net(name) != nullptr; }
  bool rename_net(IdbNet* net, string new_name);

  // setter
  IdbNet* add_net(IdbNet* net = nullptr);
  IdbNet* add_net(string name, IdbConnectType type = IdbConnectType::kNone);
  bool remove_net(string name);
  bool remove_net_only(string name) { return remove_net(name); }

  void clear_wire_list();

  // operator
  void init(int32_t size)
  {
    _net_list.reserve(size);
    _net_map.reserve(size);
  }
  bool checkConnection();
  uint64_t maxFanout();

 private:
  uint64_t _mutex_index = 0;
  IdbNonDefaultRules _non_default_rules;
  const IdbNonDefaultRules* _lef_rules = nullptr;
  std::vector<IdbNet*> _net_list;
  std::unordered_map<std::string_view, IdbNet*> _net_map;
};

class IdbCheckNode
{
 public:
  IdbCheckNode();
  ~IdbCheckNode() = default;

 private:
  IdbCoordinate<int> _coordinate;
  int _layer_id;
};

class IdbNetChecker
{
 public:
  IdbNetChecker();
  ~IdbNetChecker() = default;

  /// fucntion
  bool checkNetConnection(IdbNet* net);

 private:
};

}  // namespace idb

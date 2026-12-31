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

#include <any>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace idb {
class IdbBusBitChars;
class IdbCellMaster;
class IdbDesign;
class IdbInstance;
class IdbLayer;
class IdbNet;
class IdbPin;
class IdbPins;
class IdbRect;
class IdbSpecialNet;
class IdbTerm;
class IdbRegularWireSegment;
class IdbVia;
}  // namespace idb

namespace ilvs {
enum class ConnectType;
class Database;
class DefData;
class DesignData;
class NetRoutingGraph;
class NetlistData;
class Net;
class RoutingShape;
class Shape;
}  // namespace ilvs

namespace ilvs {

#define LVSI (ilvs::LVSInterface::getInst())

class LVSInterface
{
 public:
  static LVSInterface& getInst();
  static void destroyInst();

  void initLVS(std::map<std::string, std::any> config_map);
  void runLVS();
  void destroyLVS();
  NetlistData wrapNetlistData(idb::IdbDesign* idb_design, const idb::IdbBusBitChars* bus_bit_chars = nullptr);
  DefData wrapDefData(idb::IdbDesign* idb_design, const idb::IdbBusBitChars* bus_bit_chars = nullptr);

 private:
  struct DesignNameNormalizer;
  struct WrapConnectivityCache
  {
    WrapConnectivityCache(idb::IdbDesign* design, const DesignNameNormalizer& names);
    const DesignNameNormalizer& names;
    // Non-routing layers can share the same local layer ID.
    mutable std::unordered_map<idb::IdbLayer*, int32_t> opening_layer_ids;
    int32_t openingLayerId(idb::IdbLayer* layer) const;
    mutable std::unordered_map<idb::IdbCellMaster*, bool> physical_only_masters;
    idb::IdbSpecialNet* getSpecialNet(idb::IdbPin* pin) const;
    bool isPhysicalOnlyInstance(idb::IdbInstance* instance) const;
    bool isInternalSupplyPadFeedthrough(idb::IdbPin* pin, bool is_pg_net, const std::string& net_name) const;
    std::string getTerminalName(idb::IdbPin* pin) const;
    std::string getNormalizedDesignName(const std::string& design_name) const;
    const std::string& getNormalizedInstanceName(const std::string& instance_name) const;
    std::string getNormalizedIOPinName(const std::string& io_pin_name) const;
    std::string getNormalizedNetName(const std::string& net_name) const;

    std::unordered_map<idb::IdbNet*, ConnectType> regular_net_connect_types;
    std::unordered_map<idb::IdbSpecialNet*, std::vector<idb::IdbPin*>> wildcard_pins_by_special_net;
    std::vector<idb::IdbSpecialNet*> wildcard_special_net_list;
  };

  Database wrapDatabase();
  void wrapDie(idb::IdbDesign* idb_design, DefData& def_data);
  void wrapDesignData(idb::IdbDesign* idb_design, DesignData& design_data, const WrapConnectivityCache& cache);
  void wrapInstanceList(idb::IdbDesign* idb_design, DesignData& design_data, const WrapConnectivityCache& cache);
  void wrapInstance(idb::IdbInstance* idb_instance, DesignData& design_data, const WrapConnectivityCache& cache);
  void wrapIOPinList(idb::IdbDesign* idb_design, DesignData& design_data, const WrapConnectivityCache& cache);
  void wrapNetList(idb::IdbDesign* idb_design, DesignData& design_data, const WrapConnectivityCache& cache);
  void wrapNetPinList(idb::IdbPins* idb_pin_list, Net& net, DesignData& design_data, const WrapConnectivityCache& cache);
  bool isVerilogConstantSupplyNet(idb::IdbNet* idb_net);
  void wrapPowerGroundTerminal(idb::IdbDesign* idb_design, DesignData& design_data, const WrapConnectivityCache& cache);
  void wrapPowerGroundPin(idb::IdbPin* idb_pin, DesignData& design_data, const std::string& net_name, ConnectType connect_type,
                          std::unordered_set<idb::IdbPin*>& idb_pin_set, const WrapConnectivityCache& cache);
  void wrapDefRoutingData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  void wrapNetTerminalData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  static bool isSupplyTerm(idb::IdbTerm* term);
  bool isExternalPadSignalPin(idb::IdbPin* idb_pin);
  void wrapNetWireData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  void wrapNetViaData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  void wrapRoutingDataPin(const std::string& net_name, int32_t net_id, const std::string& terminal_name, idb::IdbPin* idb_pin, bool is_power_net,
                          bool is_ground_net, DefData& def_data, const WrapConnectivityCache& cache);
  RoutingShape wrapRoutingDataShape(idb::IdbLayer* idb_layer, const idb::IdbRect& idb_rect);
  int32_t appendRoutingShape(NetRoutingGraph& net_routing_graph, RoutingShape routing_shape);
  void wrapRoutingDataVia(idb::IdbVia* idb_via, NetRoutingGraph& net_routing_graph, std::vector<int32_t>* shape_idx_sink = nullptr);
  void wrapSpecialNetTerminalData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  void wrapSpecialNetWireData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  void wrapSpecialNetViaData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  void wrapObstacleData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  Shape wrapShape(int32_t layer_idx, idb::IdbRect idb_rect);
  idb::IdbRect getPhysicalSegmentRect(idb::IdbRegularWireSegment* idb_segment);

  LVSInterface() = default;
  LVSInterface(const LVSInterface& other) = delete;
  LVSInterface(LVSInterface&& other) = delete;
  ~LVSInterface() = default;
  LVSInterface& operator=(const LVSInterface& other) = delete;
  LVSInterface& operator=(LVSInterface&& other) = delete;
};

}  // namespace ilvs

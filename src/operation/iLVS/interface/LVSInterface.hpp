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
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace idb {
class IdbBusBitChars;
class IdbDesign;
class IdbInstance;
class IdbLayer;
class IdbNet;
class IdbPin;
class IdbPins;
class IdbRect;
class IdbSpecialNet;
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
  // Releases an incomplete read-only LVS session without producing reports.
  void abortLVS() noexcept;
#endif

 private:
  struct WrapConnectivityCache
  {
    explicit WrapConnectivityCache(idb::IdbDesign* design);

    std::unordered_map<idb::IdbNet*, ConnectType> regular_net_connect_types;
    std::unordered_map<idb::IdbSpecialNet*, std::vector<idb::IdbPin*>> wildcard_pins_by_special_net;
    std::vector<idb::IdbSpecialNet*> wildcard_special_net_list;
  };

#if 1  // 输入
  void input(std::map<std::string, std::any>& config_map);
  void wrapConfig(std::map<std::string, std::any>& config_map);
  void wrapDatabase();
  // A backend adapter can replace legacy iDB wrapping for one session.
  // Clearing the hook restores the direct iDB path.
  void setDatabaseWrapper(std::function<void()> database_wrapper);
  NetlistData wrapNetlistData(idb::IdbDesign* idb_design);
  DefData wrapDefData(idb::IdbDesign* idb_design);
  void wrapDie(idb::IdbDesign* idb_design, DefData& def_data);
  void wrapDesignData(idb::IdbDesign* idb_design, DesignData& design_data, const WrapConnectivityCache& cache);
  void wrapInstanceList(idb::IdbDesign* idb_design, DesignData& design_data);
  void wrapInstance(idb::IdbInstance* idb_instance, DesignData& design_data);
  void wrapIOPinList(idb::IdbDesign* idb_design, DesignData& design_data);
  std::string wrapDesignTerminal(idb::IdbPin* idb_pin);
  void wrapNetList(idb::IdbDesign* idb_design, DesignData& design_data, const WrapConnectivityCache& cache);
  void wrapNetPinList(idb::IdbPins* idb_pin_list, Net& net);
  bool isVerilogConstantSupplyNet(idb::IdbNet* idb_net);
  void wrapPowerGroundTerminal(idb::IdbDesign* idb_design, DesignData& design_data, const WrapConnectivityCache& cache);
  void wrapPowerGroundPin(idb::IdbPin* idb_pin, DesignData& design_data, const std::string& net_name, ConnectType connect_type,
                          std::unordered_set<idb::IdbPin*>& idb_pin_set);
  void wrapDefRoutingData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  void wrapNetTerminalData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  bool isExternalPadSignalPin(idb::IdbPin* idb_pin);
  void wrapNetWireData(idb::IdbDesign* idb_design, DefData& def_data);
  void wrapNetViaData(idb::IdbDesign* idb_design, DefData& def_data);
  void wrapRoutingDataPin(const std::string& net_name, int32_t net_id, const std::string& terminal_name, idb::IdbPin* idb_pin, bool is_power_net,
                          bool is_ground_net, DefData& def_data);
  RoutingShape wrapRoutingDataShape(idb::IdbLayer* idb_layer, const idb::IdbRect& idb_rect);
  int32_t appendRoutingShape(NetRoutingGraph& net_routing_graph, RoutingShape routing_shape);
  void wrapRoutingDataVia(idb::IdbVia* idb_via, NetRoutingGraph& net_routing_graph, std::vector<int32_t>* shape_idx_sink = nullptr);
  void wrapSpecialNetTerminalData(idb::IdbDesign* idb_design, DefData& def_data, const WrapConnectivityCache& cache);
  void wrapSpecialNetWireData(idb::IdbDesign* idb_design, DefData& def_data);
  void wrapSpecialNetViaData(idb::IdbDesign* idb_design, DefData& def_data);
  void wrapObstacleData(idb::IdbDesign* idb_design, DefData& def_data, bool has_wildcard_pins);
  Shape wrapShape(int32_t layer_idx, idb::IdbRect idb_rect);
  idb::IdbRect getPhysicalSegmentRect(idb::IdbRegularWireSegment* idb_segment);
  std::string getTerminalName(idb::IdbPin* idb_pin);
  struct DesignNameNormalizer;

  static LVSInterface* _lvs_interface_instance;
  std::function<void()> _database_wrapper;

  LVSInterface() = default;
  LVSInterface(const LVSInterface& other) = delete;
  LVSInterface(LVSInterface&& other) = delete;
  ~LVSInterface() = default;
  LVSInterface& operator=(const LVSInterface& other) = delete;
  LVSInterface& operator=(LVSInterface&& other) = delete;
};

}  // namespace ilvs

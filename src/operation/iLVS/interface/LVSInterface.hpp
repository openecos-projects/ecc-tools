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
  // Bind the design source before starting an LVS session.
  void setDatabaseWrapper(std::function<void()> database_wrapper);
#endif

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

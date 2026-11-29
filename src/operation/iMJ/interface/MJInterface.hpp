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
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "MJDesignSource.hpp"

#if 1  // 前向声明

namespace idb {
class IdbDesign;
class IdbLayout;
class IdbRect;
class IdbVia;
class IdbSpecialNet;
class IdbLayerRouting;
class IdbLayerCut;
class IdbNet;
class IdbPin;
enum class IdbLayerDirection : uint8_t;
enum class IdbConnectType : uint8_t;
class IdbRegularWireSegment;
}  // namespace idb

namespace imj {
class DAModel;
class DAPin;
class DCModel;
class DCNet;
class DCRect;
class DCRoute;
class DCLayerRect;
enum class DCPinType;
class RoutingLayer;
class CutLayer;
class LayerCoord;
class LayerRect;
template <typename T>
class Segment;
class Net;
class Pin;
enum class Direction;
enum class ConnectType;
class EXTLayerRect;
class TAPanel;
class PlanarCoord;
}  // namespace imj

namespace ecc_feature {
class MJSummary;
class FeatureManager;
}  // namespace ecc_feature

#endif

namespace imj {

using DesignOperations = MJDesignSource;

#define MJI (imj::MJInterface::getInst())

class MJInterface
{
 public:
  static MJInterface& getInst()
  {
    if (_mj_interface_instance == nullptr) {
      _mj_interface_instance = new MJInterface();
    }
    return *_mj_interface_instance;
  }
  static void destroyInst();

#if 1  // 外部调用MJ的API

#if 1  // iMJ
  void initMJ(MJConfigMap config_map);
  void insertFiller(MJConfigMap config_map);
  void insertMetal(MJConfigMap config_map);
  void checkAntenna(MJConfigMap config_map);
  bool repairAntenna(MJConfigMap config_map);
  void flattenDef(MJConfigMap config_map);
  void analyzeDriver();
  void cutDEF(MJConfigMap config_map);
  void destroyMJ();
  void abortMJ() noexcept;
#endif

#endif

#if 1  // MJ调用外部的API

#if 1  // TopData

#if 1  // input
  void input(MJConfigMap& config_map);
  void wrapConfig(MJConfigMap& config_map);
  void wrapDriverDesign(DAModel& da_model);
  std::set<std::string> getDriverPGNetNameSet(idb::IdbDesign* design);
  std::vector<idb::IdbPin*> getSpecialNetPinList(idb::IdbDesign* design, idb::IdbSpecialNet* net, bool is_io);
  DAPin wrapDriverPin(idb::IdbPin* pin, bool is_io);
  void wrapCutDesign(DCModel& dc_model);
  void wrapCutFloorplan(DCModel& dc_model);
  DCRect wrapCutRect(idb::IdbRect* rect);
  void wrapCutObjectList(DCModel& dc_model);
  std::vector<DCLayerRect> wrapCutPinShapeList(idb::IdbPin* pin);
  std::vector<DCLayerRect> wrapCutViaShapeList(idb::IdbVia* via);
  DCRect wrapCutViaRect(idb::IdbVia* via);
  void wrapCutNetList(DCModel& dc_model);
  DCPinType wrapCutPinType(idb::IdbPin* pin);
  std::set<std::string> wrapCutPinLayerNameSet(idb::IdbPin* pin);
  void wrapCutRouteList(DCNet& net);
  DCRect wrapCutWireRect(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t width, int32_t ext1, int32_t ext2);
#endif

#if 1  // output
  void output();
#endif

#endif

#endif

  // Supplying any operation selects an external design source. Clearing the
  // group restores the legacy iDB implementation for all iMJ stages.
  void setDesignSource(MJDesignSource source);
  void setDesignOperations(DesignOperations operations) { setDesignSource(std::move(operations)); }
  void clearDesignOperations() noexcept { _design_source = {}; }
  [[nodiscard]] bool hasDesignOperations() const noexcept;

  // Runtime-only result from an external design operation. The legacy checker
  // keeps its upstream reporting API; its adaptor returns a summary separately.
  // A zero violation count must be read with checked/coverage_complete.
  [[nodiscard]] const NativeAntennaSummary& lastAntennaSummary() const noexcept { return _last_antenna_summary; }

 private:
  static MJInterface* _mj_interface_instance;
  MJDesignSource _design_source;
  NativeAntennaSummary _last_antenna_summary;

  MJInterface() = default;
  MJInterface(const MJInterface& other) = delete;
  MJInterface(MJInterface&& other) = delete;
  ~MJInterface() = default;
  MJInterface& operator=(const MJInterface& other) = delete;
  MJInterface& operator=(MJInterface&& other) = delete;
  // function
};

}  // namespace imj

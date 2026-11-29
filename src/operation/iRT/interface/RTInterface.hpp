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

#include "EarlyRouteCongestionGrid.hpp"

#include <any>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../../../database/interaction/RT_DRC/ids.hpp"

#if 1  // 前向声明

namespace idb {
class IdbLayer;
class IdbVia;
class IdbLayerRouting;
class IdbLayerCut;
class IdbNet;
class IdbPin;
class IdbInstance;
enum class IdbLayerDirection : uint8_t;
enum class IdbConnectType : uint8_t;
class IdbRegularWireSegment;
}  // namespace idb

namespace irt {
class RTDesignSource;
class RoutingLayer;
class CutLayer;
class Violation;
enum class ViolationType;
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
enum class MacroPinEdge;
}  // namespace irt

namespace ecc_feature {
class RTSummary;
class FeatureManager;
}  // namespace ecc_feature

#endif

namespace irt {

#define RTI (irt::RTInterface::getInst())

class RTInterface
{
 public:
  static RTInterface& getInst();
  static void destroyInst();

#if 1  // 外部调用RT的API

#if 1  // iRT
  void initRT(std::map<std::string, std::any> config_map);
  void runERT(std::map<std::string, std::any> config_map);
  // Available after EGR 2D or later, until the next initialization or abort.
  [[nodiscard]] const EarlyRouteCongestionGrid& exportEarlyRouteCongestionGrid() const noexcept
  {
    return _early_route_congestion;
  }
  bool runRT();
  enum class CheckpointStage : uint32_t { kPA = 1, kGR, kTA, kDR };
  static void saveStageCheckpoint(const std::filesystem::path& directory, CheckpointStage stage, Database& database, const Config& config);
  static void loadStageCheckpoint(const std::filesystem::path& directory, CheckpointStage stage, Database& database, const Config& config);
  void destroyRT();
  // Releases a partially initialized run without publishing routing results.
  // Callers use this after an algorithm failure before detaching the source.
  void abortRT();
#endif

#endif

#if 1  // RT调用外部的API

#if 1  // TopData

#if 1  // input
  // The source and its backing database outlive the routing session. A null
  // source selects the original iDB input/output path.
  void setDesignSource(std::shared_ptr<RTDesignSource> source);
  void input(std::map<std::string, std::any>& config_map);
  void wrapConfig(std::map<std::string, std::any>& config_map);
  void wrapDatabase();
  void wrapDBInfo();
  void wrapMicronDBU();
  void wrapManufactureGrid();
  void wrapDie();
  void wrapRow();
  void wrapLayerList();
  void wrapTrackAxis(RoutingLayer& routing_layer, idb::IdbLayerRouting* idb_layer);
  void wrapRoutingDesignRule(RoutingLayer& routing_layer, idb::IdbLayerRouting* idb_layer);
  void wrapCutDesignRule(CutLayer& cut_layer, idb::IdbLayerCut* idb_layer);
  void wrapLayerInfo();
  void wrapLayerViaMasterList();
  void wrapObstacleList();
  void wrapMacroList();
  void wrapMacroObsList();
  void wrapNetList();
  bool isSkipping(idb::IdbNet* idb_net, bool with_log);
  void wrapPinList(Net& net, idb::IdbNet* idb_net);
  void wrapPinShapeList(Pin& pin, idb::IdbPin* idb_pin);
  MacroPinEdge getMacroPinEdge(Pin& pin);
  int32_t getPreferredConnLayerIdx(Pin& pin);
  void wrapDrivenPin(Net& net, idb::IdbNet* idb_net);
  Direction getRTDirectionByDB(idb::IdbLayerDirection idb_direction);
  ConnectType getRTConnectTypeByDB(idb::IdbConnectType idb_connect_type);
#endif

#if 1  // output
  void output(bool release_routes = false);
  void outputTrackGrid();
  void outputGCellGrid();
  void outputNetList(bool release_routes = false);
  void outputSummary();
#endif

#if 1  // convert idb
  idb::IdbRegularWireSegment* getIDBSegmentByNetPatch(const EXTLayerRect& patch, idb::IdbLayer* layer);
  idb::IdbRegularWireSegment* getIDBWire(const Segment<LayerCoord>& segment, idb::IdbLayer* layer);
  idb::IdbRegularWireSegment* getIDBVia(const Segment<LayerCoord>& segment, idb::IdbVia* via, idb::IdbLayer* top_layer);
#endif

#endif

#if 1  // iDRC
  void initIDRC();
  void destroyIDRC();
  int32_t getDRCClusterPitch();
  std::vector<int32_t> getDRCEnvOnlyRoutingLayers();
  std::vector<Violation> getViolationList(std::vector<std::pair<EXTLayerRect*, bool>>& env_shape_list,
                                          std::map<int32_t, std::vector<std::pair<EXTLayerRect*, bool>>>& net_pin_shape_map,
                                          std::map<int32_t, std::vector<Segment<LayerCoord>*>>& net_result_map,
                                          std::map<int32_t, std::vector<EXTLayerRect*>>& net_patch_map, const std::set<ViolationType>& check_type_set,
                                          std::vector<LayerRect>& check_region_list, const ids::VerificationOptions* options = nullptr,
                                          bool check_default_macro = false);
  std::vector<Violation> getViolationList(const std::vector<ids::Shape>& ids_env_shape_list, const std::vector<ids::Shape>& ids_result_shape_list,
                                          const std::set<ViolationType>& check_type_set, const std::vector<LayerRect>& check_region_list,
                                          const ids::VerificationOptions* options = nullptr, bool check_default_macro = false);
  void flattenDRCEnvironment(const std::vector<std::pair<EXTLayerRect*, bool>>& env_shape_list,
                                        const std::map<int32_t, std::vector<std::pair<EXTLayerRect*, bool>>>& net_pin_shape_map,
                                        std::vector<ids::Shape>& ids_env_shape_list);
  void appendIDSShapes(int32_t net_idx, Segment<LayerCoord>& segment, std::vector<ids::Shape>& shape_list);
  ids::Shape getIDSShape(int32_t net_idx, LayerRect layer_rect, bool is_routing);
#endif

#endif

 private:
  friend class GlobalRouter;
  friend class DetailedRouter;
  friend struct DRRefinementImpl;
  static void saveDRCheckpoint(const std::filesystem::path& directory, DRCheckpointStage stage, DRModelResult& result,
                               DRCheckpointMetadata metadata, DRMiddleCheckpoint* middle = nullptr);
  static DRCheckpointMetadata loadDRCheckpoint(const std::filesystem::path& directory, DRCheckpointStage stage, DRModelResult& result,
                                               DRMiddleCheckpoint* middle = nullptr);
  static void saveBaseGRCheckpoint(const std::filesystem::path& directory, const GlobalRouter& router);
  static void loadBaseGRCheckpoint(const std::filesystem::path& directory, GlobalRouter& router);

  static RTInterface* _rt_interface_instance;
  std::shared_ptr<RTDesignSource> _design_source;
  EarlyRouteCongestionGrid _early_route_congestion;

  RTInterface() = default;
  RTInterface(const RTInterface& other) = delete;
  RTInterface(RTInterface&& other) = delete;
  ~RTInterface();
  RTInterface& operator=(const RTInterface& other) = delete;
  RTInterface& operator=(RTInterface&& other) = delete;
  void abortIDRC();
  // function
  bool _rt_initialized = false;
  bool _topo_initialized = false;
  bool _drc_engine_initialized = false;
  bool _idrc_initialized = false;
  void initRegionRoute();
  void initNetSteinerLengthMap();
  void destroyRT(bool write_result);
  void outputDef(const std::string& def_name);
};

}  // namespace irt

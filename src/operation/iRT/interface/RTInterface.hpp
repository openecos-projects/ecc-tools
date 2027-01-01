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
#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../../database/interaction/RT_DRC/ids.hpp"

#if 1  // 前向声明

namespace idb {
class IdbLayer;
class IdbTrackGridList;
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
class Database;
class DRModelResult;
enum class DRCheckpointStage : uint32_t;
struct DRCheckpointMetadata;
struct DRMiddleCheckpoint;
class Config;
class GlobalRouter;
struct GRTree;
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

struct DetailedRouteSummary
{
  bool measured = false;
  uint64_t within_net_violations = 0;
  uint64_t among_net_violations = 0;
  uint64_t total_violations = 0;
  uint64_t total_vias = 0;
  uint64_t total_patches = 0;
  double total_wirelength_um = 0.0;
};

class RTInterface
{
 public:
  static RTInterface& getInst();
  static void destroyInst();

#if 1  // 外部调用RT的API

#if 1  // iRT
  void initRT(std::map<std::string, std::any> config_map);
  void runERT(std::map<std::string, std::any> config_map);
  bool runRT();
  // Resident GlobalRoute lifecycle for iECO (runs PA -> GR and keeps RTDM + RTGR alive in memory,
  // then hands off directly to TA -> DR -> SO without repeating full-chip GR).
  bool initAndRunGlobalRouteResident(std::map<std::string, std::any> config_map);
  bool finishDetailedRouteFromResidentGr(const std::unordered_map<std::string, GRTree>& preserved_trees,
                                         bool netlist_or_placement_mutated);
  void abortResidentGlobalRoute();
  bool hasResidentGlobalRoute() const { return _resident_gr_active; }
  void clearLastDetailedRouteSummary();
  DetailedRouteSummary getLastDetailedRouteSummary() const;
  std::string checkGlobalRouteRegion(const std::array<int32_t, 4>& bbox);
  std::string checkGlobalRouteRegions(const std::vector<std::array<int32_t, 4>>& bboxes, bool export_overflow_maps = false);
  enum class CheckpointStage : uint32_t
  {
    kPA = 1,
    kGR,
    kTA,
    kDR
  };
  static void saveStageCheckpoint(const std::filesystem::path& directory, CheckpointStage stage, Database& database, const Config& config);
  static void loadStageCheckpoint(const std::filesystem::path& directory, CheckpointStage stage, Database& database, const Config& config);
  void destroyRT();
#endif

#endif

#if 1  // RT调用外部的API

#if 1  // TopData

#if 1  // input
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
  ids::Shape getIDSShape(int32_t net_idx, const EXTLayerRect* fixed_rect, bool is_routing);
#endif

#endif

 private:
  static void importTrackAxis(RoutingLayer& layer, idb::IdbLayerRouting& source, idb::IdbTrackGridList* records);
  static void backfillTrackAxis(RoutingLayer& layer, idb::IdbLayerRouting& source, idb::IdbTrackGridList& records);
  friend class GlobalRouter;
  friend struct GlobalRouterTestAccess;
  friend class DetailedRouter;
  friend struct DRRefinementImpl;
  static void saveDRCheckpoint(const std::filesystem::path& directory, DRCheckpointStage stage, DRModelResult& result, DRCheckpointMetadata metadata,
                               DRMiddleCheckpoint* middle = nullptr);
  static DRCheckpointMetadata loadDRCheckpoint(const std::filesystem::path& directory, DRCheckpointStage stage, DRModelResult& result,
                                               DRMiddleCheckpoint* middle = nullptr);
  static void saveBaseGRCheckpoint(const std::filesystem::path& directory, const GlobalRouter& router);
  static void loadBaseGRCheckpoint(const std::filesystem::path& directory, GlobalRouter& router);

  static RTInterface* _rt_interface_instance;
  bool _rt_initialized = false;
  bool _eco_dirty_nets_enabled = false;
  bool _eco_routing_succeeded = false;
  std::unordered_set<std::string> _eco_dirty_nets;
  bool _resident_gr_active = false;
  std::map<std::string, std::any> _resident_config_map;

  RTInterface() = default;
  RTInterface(const RTInterface& other) = delete;
  RTInterface(RTInterface&& other) = delete;
  ~RTInterface() = default;
  RTInterface& operator=(const RTInterface& other) = delete;
  RTInterface& operator=(RTInterface&& other) = delete;
  // function
  void initRegionRoute();
  bool runRouting(const std::vector<std::array<int32_t, 4>>* bboxes, std::string& evidence, bool export_overflow_maps = false);
  void initNetSteinerLengthMap();
  void destroyRT(bool write_result);
  void outputDef(const std::string& def_name);
};

}  // namespace irt

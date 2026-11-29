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
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "FPDesignSource.hpp"

#if 1  // 前向声明

namespace idb {
class IdbInstance;
class IdbLayout;
class IdbLayerCut;
class IdbLayerRouting;
class IdbPin;
class IdbSpecialWire;
class IdbVia;
enum class IdbConnectDirection : uint8_t;
enum class IdbOrient : uint8_t;
}  // namespace idb

#endif

namespace ifp {

class Config;
class Instance;
class InstancePinShape;
class PGSegment;
enum class IOPinDirection;
enum class PlacementOrientation;

// Per-layer enclosure and cut array selected for one generated via.
struct PGViaGeometry
{
  int32_t cut_row_num = 0;
  int32_t cut_col_num = 0;
  int32_t bottom_enclosure_x = 0;
  int32_t bottom_enclosure_y = 0;
  int32_t top_enclosure_x = 0;
  int32_t top_enclosure_y = 0;
};

// Cached metal enclosure rectangle relative to a via center (0, 0).
struct PGViaLayerRect
{
  std::string layer_name;
  int32_t ll_x = 0;
  int32_t ll_y = 0;
  int32_t ur_x = 0;
  int32_t ur_y = 0;
};

#define FPI (ifp::FPInterface::getInst())

class FPInterface
{
 public:
  static FPInterface& getInst();
  static void destroyInst();

#if 1  // 外部调用FP的API

#if 1  // iFP
  void initFP(std::map<std::string, std::any> config_map);
  void runSimpleFP();
  void runMacroPlacement();
  void runFP();
  void destroyFP();
  // Drops the private iFP work model after a failed stage.  Unlike destroyFP,
  // this deliberately does not submit partially computed data to a database.
  void abortFP();
#endif

#if 1  // debug iFP
  void debugInputMacro(std::map<std::string, std::any> config_map);
#endif

#endif

#if 1  // FP调用外部的API

#if 1  // TopData

#if 1  // input
  // A non-null source selects an external database adapter. Clearing it
  // restores the legacy iDB path for callers that still use it.
  void setDesignSource(std::shared_ptr<FPDesignSource> source);
  void input(std::map<std::string, std::any>& config_map);
  void wrapConfig(std::map<std::string, std::any>& config_map);
  void wrapDatabase();
  void wrapDBInfo();
  void wrapMicronDBU();
  void wrapManufactureGrid();
  void wrapCellArea();
  void wrapSiteMap();
  void wrapCellMasterMap();
  std::vector<InstancePinShape> getPlacedShapes(const Instance& instance, const std::vector<InstancePinShape>& shapes);
  void wrapRoutingLayerList();
  void wrapInstanceList();
  void wrapMacroPinShapeList(idb::IdbInstance* idb_instance, Instance& instance);
  void wrapPlacedMacroPinShapeList(idb::IdbInstance* idb_instance, Instance& instance);
  void wrapUnplacedMacroPinShapeList(idb::IdbInstance* idb_instance, Instance& instance);
  PlacementOrientation wrapPlacementOrientation(idb::IdbOrient idb_orient);
  void wrapNetList();
  void wrapIOPinList();
#endif

#if 1  // output
  void output();
  void outputInstanceNameChanges();
  void outputFloorplan();
  void outputDie();
  void outputCore();
  void outputRowList();
  idb::IdbOrient unwrapPlacementOrientation(PlacementOrientation orient);
  void outputTrackList();
  void outputPGNetList();
  void outputPGIOPinList();
  void resetPGViaAdjustment();
  idb::IdbConnectDirection unwrapIOPinDirection(IOPinDirection io_pin_direction);
  void outputIOPinList();
  void outputIOInstancePlacement();
  void outputMacroPlacement();
  void outputMacroHalo();
  void outputMacroRouteHalo();
  void outputMacroRoutingBlockages();
  void outputNewInstanceList();
  void outputPGSegmentList();
  void adjustPGLineSegmentListByViaEnclosure();
  idb::IdbVia* getIDBVia(idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment);
  std::vector<idb::IdbVia*> getPGViaStack(PGSegment& pg_segment);
  // Minimum per-axis span that can host one cut between two layers.
  std::pair<int32_t, int32_t> getPGViaMinSize(const std::string& bottom_layer_name, const std::string& top_layer_name);
  // Minimum square span that satisfies every cut rule between two layers.
  int32_t getPGViaMinSpan(const std::string& bottom_layer_name, const std::string& top_layer_name);
  int32_t getRoutingLayerSpacing(const std::string& layer_name, int32_t width, int32_t parallel_length = 0);
  std::vector<InstancePinShape> getPGViaShapes(PGSegment& pg_segment);
  idb::IdbVia* buildIDBVia(std::string via_name, idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment);
  PGViaGeometry getIDBViaGeometry(idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment);
  int32_t getCoreObsMaxViaHeight(idb::IdbLayerRouting* routing_layer, int32_t via_width = 0);
  PGSegment resolveEffectiveViaSegment(idb::IdbLayerCut* idb_cut_layer, const PGSegment& pg_segment);
  bool adjustIDBViaEnclosureArea(idb::IdbLayerRouting* idb_layer, int32_t cut_width, int32_t cut_height, PGSegment& pg_segment, int32_t& enclosure_x,
                                 int32_t& enclosure_y);
  bool adjustLineSegmentByViaEnclosure(std::vector<PGSegment*>& line_segment_list, int32_t enclosure_ll_x, int32_t enclosure_ll_y, int32_t enclosure_ur_x,
                                       int32_t enclosure_ur_y);
  bool outputPGVia(idb::IdbSpecialWire* idb_special_wire, PGSegment& pg_segment);
#endif

#endif

#endif

 private:
  static FPInterface* _fp_interface_instance;
  enum class RunCommitState
  {
    kFailed,
    kReady,
    kPendingFullOutput,
    kCommitted
  };
  RunCommitState _run_state = RunCommitState::kFailed;
  int _previous_max_threads = 0;
  // Cleared when a new design is loaded; keyed by layer names / via geometry.
  using CoreObsViaCapKey = std::tuple<const idb::IdbLayout*, const idb::IdbLayerRouting*, int32_t, size_t, size_t>;
  std::map<std::pair<std::string, std::string>, std::pair<int32_t, int32_t>> _pg_via_min_size_cache;
  std::map<std::string, std::vector<idb::IdbVia*>> _pg_via_stack_cache;
  std::map<std::string, std::vector<PGViaLayerRect>> _pg_via_shapes_cache;
  std::map<CoreObsViaCapKey, int32_t> _core_obs_max_via_height_cache;
  size_t _adjusted_via_count = 0;
  std::shared_ptr<FPDesignSource> _design_source;

  FPInterface() = default;
  FPInterface(const FPInterface& other) = delete;
  FPInterface(FPInterface&& other) = delete;
  ~FPInterface() = default;
  FPInterface& operator=(const FPInterface& other) = delete;
  FPInterface& operator=(FPInterface&& other) = delete;
  // function
  struct MacroPlacement
  {
    std::string name;
    int32_t x;
    int32_t y;
    int32_t ur_x;
    int32_t ur_y;
    PlacementOrientation orient;
  };
  static std::vector<MacroPlacement> parseMacroPlacements(const std::string& path, int32_t dbu, bool debug_format);
  static int32_t checkedMicronDBU();
  static void validateMicronRanges(int32_t dbu);
  static bool isPGIOPin(idb::IdbPin& pin, const Config& config);
  void inputMacroPlacement(const std::string& macro_place_file_path);
};

}  // namespace ifp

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
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#if 1  // 前向声明

namespace idb {
class IdbDesign;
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

class CellMaster;
class Config;
class Instance;
class InstancePinShape;
struct PGDesignCutObstacle;  // Defined with the geometry types in InstancePinShape.hpp.
class PGSegment;
class PlanarCoord;
enum class IOPinDirection;
enum class PlacementOrientation;

struct PGCutSpacingRule
{
  int32_t diff_net = 0;
  int32_t same_net = 0;
  // Signed LEF58 PRL. iDRC expands the perpendicular axis by -prl.
  int32_t prl = -1;
  int32_t prl_spacing = -1;
  bool has_same_net = false;

  bool sameNetUsesPrl() const { return !has_same_net && prl_spacing >= 0; }
};

// Per-layer enclosure and cut array selected for one generated via.
struct PGViaGeometry
{
  int32_t cut_row_num = 0;
  int32_t cut_col_num = 0;
  int32_t bottom_enclosure_x = 0;
  int32_t bottom_enclosure_y = 0;
  int32_t top_enclosure_x = 0;
  int32_t top_enclosure_y = 0;
  // Centre-to-centre cut pitch the array was sized with.
  int32_t cut_pitch_x = 0;
  int32_t cut_pitch_y = 0;
};

// Rectangle relative to a via center (0, 0).
struct PGViaLayerRect
{
  std::string layer_name;
  int32_t ll_x = 0;
  int32_t ll_y = 0;
  int32_t ur_x = 0;
  int32_t ur_y = 0;
};

struct PGViaPlan
{
  std::vector<PGViaLayerRect> metal_shapes;
  std::vector<PGViaLayerRect> cut_shapes;
};

// A cached transition describes the technology geometry. The DEF master is
// resolved from the live design each time, including after IdbVias::reset().
struct PGViaTransition
{
  idb::IdbLayerCut* layer;
  std::string name;
  PGViaGeometry geometry;
};

struct RetainedObstacle
{
  std::string layer_name;
  std::string net_name;
  int32_t ll_x = 0;
  int32_t ll_y = 0;
  int32_t ur_x = 0;
  int32_t ur_y = 0;
  int32_t min_spacing = 0;
  bool is_cut = false;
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
  void debugInputMacro(std::map<std::string, std::any> config_map);
#endif

#endif

#if 1  // FP调用外部的API

#if 1  // TopData

#if 1  // input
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
  void refreshPlacedMacroPinShapes(Instance& instance, bool was_placed);
  std::vector<InstancePinShape> getPlacedPinCutShapes(const Instance& instance, const CellMaster& master);
  PlanarCoord transformMasterPoint(const Instance& instance, const CellMaster& master, int32_t local_x, int32_t local_y);
  std::vector<PGDesignCutObstacle> getDesignCutObstacles(const std::set<std::string>& replaced_special_nets);
  void wrapRoutingLayerList();
  void wrapInstanceList();
  void wrapMacroPinShapeList(idb::IdbInstance* idb_instance, Instance& instance);
  void wrapPlacedMacroPinShapeList(idb::IdbInstance* idb_instance, Instance& instance);
  void wrapUnplacedMacroPinShapeList(idb::IdbInstance* idb_instance, Instance& instance);
  PlacementOrientation wrapPlacementOrientation(idb::IdbOrient idb_orient);
  void wrapNetList();
  void wrapIOPinList();
  bool hasExistingPGRouting(const std::string& net_name);
  std::vector<RetainedObstacle> getRetainedRoutingObstacles(const std::set<std::string>& replaced_special_nets = {});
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
  PGCutSpacingRule getCutLayerSpacingRule(const std::string& cut_layer_name);
  int32_t getCutLayerSpacing(const std::string& cut_layer_name, bool same_net = false);
  std::vector<std::string> getPGViaCutLayerNames(const std::string& bottom_layer_name, const std::string& top_layer_name);
  std::pair<int32_t, int32_t> getPGViaCutPitch(const std::string& cut_layer_name);
  // Routing enclosures and individual cuts are queried separately.
  std::vector<InstancePinShape> getPGViaShapes(PGSegment& pg_segment);
  std::vector<InstancePinShape> getPGViaCutShapes(PGSegment& pg_segment);
  // Count occupied slots without materializing generated cut rectangles.
  size_t getPGViaCutCount(PGSegment& pg_segment);
  void applyViaEnclosureAdjustment(std::vector<PGSegment>& segments);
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
  using PGViaKey = std::tuple<const idb::IdbLayout*, const idb::IdbDesign*, int32_t, std::string, std::string, std::string, int32_t, int32_t, bool, size_t>;
  void clearPGViaCaches();
  static PGViaKey getPGViaKey(const PGSegment& pg_segment);
  const std::vector<PGViaTransition>& getPGViaTransitions(const PGSegment& pg_segment, const PGViaKey& key);
  std::shared_ptr<const PGViaPlan> getPGViaPlan(const PGSegment& pg_segment);
  using CoreObsViaCapKey = std::tuple<const idb::IdbLayout*, const idb::IdbLayerRouting*, int32_t, int32_t, size_t, size_t>;
  std::map<std::tuple<std::string, std::string, size_t>, std::pair<int32_t, int32_t>> _pg_via_min_size_cache;
  std::map<PGViaKey, std::vector<PGViaTransition>> _pg_via_stack_cache;
  std::map<PGViaKey, std::shared_ptr<const PGViaPlan>> _pg_via_plan_cache;
  size_t _pg_via_cached_cuts = 0;
  std::map<CoreObsViaCapKey, int32_t> _core_obs_max_via_height_cache;
  size_t _adjusted_via_count = 0;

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

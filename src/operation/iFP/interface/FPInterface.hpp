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
#include <utility>
#include <vector>

#include "FPDesignSource.hpp"

namespace ifp {

class CellMaster;
class Instance;
class PlanarCoord;
class InstancePinShape;
struct PGDesignCutObstacle;
class PGSegment;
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

// Cached metal enclosure rectangle relative to a via center (0, 0).
struct PGViaLayerRect
{
  std::string layer_name;
  int32_t ll_x = 0;
  int32_t ll_y = 0;
  int32_t ur_x = 0;
  int32_t ur_y = 0;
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
  void runFP();
  void runMacroPlacement();
  void destroyFP();
  // Drops the private iFP work model after a failed stage.  Unlike destroyFP,
  // this deliberately does not submit partially computed data to a database.
  void abortFP();
#endif

#if 1  // debug iFP
#endif

#endif

#if 1  // FP调用外部的API

#if 1  // TopData

#if 1  // input
  // Bind the design source before starting a floorplan session.
  void setDesignSource(std::shared_ptr<FPDesignSource> source);
  void input(std::map<std::string, std::any>& config_map);
  void wrapConfig(std::map<std::string, std::any>& config_map);
  void wrapDatabase();
  void refreshPlacedMacroPinShapes(Instance& instance, bool was_placed);
  PlanarCoord transformMasterPoint(const Instance& instance, const CellMaster& master, int32_t local_x, int32_t local_y);
  bool hasExistingPGRouting(const std::string& net_name);
  std::vector<RetainedObstacle> getRetainedRoutingObstacles(const std::set<std::string>& replaced_special_nets = {});
  std::pair<int32_t, int32_t> getPGViaCutPitch(const std::string& cut_layer_name);
  void applyViaEnclosureAdjustment(std::vector<PGSegment>& segments);
  std::vector<InstancePinShape> getPlacedPinCutShapes(const Instance& instance, const CellMaster& master);
  std::vector<PGDesignCutObstacle> getDesignCutObstacles(const std::set<std::string>& replaced_special_nets);
  std::vector<InstancePinShape> getPlacedShapes(const Instance& instance, const std::vector<InstancePinShape>& shapes);
#endif

#if 1  // output
  void output();
  void resetPGViaAdjustment();
  void adjustPGLineSegmentListByViaEnclosure();
  int32_t getRoutingLayerSpacing(const std::string& layer_name, int32_t width, int32_t parallel_length = 0);
  // Minimum per-axis span that can host one cut between two layers.
  std::pair<int32_t, int32_t> getPGViaMinSize(const std::string& bottom_layer_name, const std::string& top_layer_name);
  // Minimum square span that satisfies every cut rule between two layers.
  int32_t getPGViaMinSpan(const std::string& bottom_layer_name, const std::string& top_layer_name);
  PGCutSpacingRule getCutLayerSpacingRule(const std::string& cut_layer_name);
  int32_t getCutLayerSpacing(const std::string& cut_layer_name, bool same_net = false);
  std::vector<std::string> getPGViaCutLayerNames(const std::string& bottom_layer_name, const std::string& top_layer_name);
  // Routing enclosures and individual cuts are queried separately.
  std::vector<InstancePinShape> getPGViaShapes(PGSegment& pg_segment);
  std::vector<InstancePinShape> getPGViaCutShapes(PGSegment& pg_segment);
  // Count occupied slots without materializing generated cut rectangles.
  size_t getPGViaCutCount(PGSegment& pg_segment);
  bool adjustLineSegmentByViaEnclosure(std::vector<PGSegment*>& line_segment_list, int32_t enclosure_ll_x, int32_t enclosure_ll_y, int32_t enclosure_ur_x,
                                       int32_t enclosure_ur_y);
#endif

#endif

#endif

 private:
  static FPInterface* _fp_interface_instance;
  bool _run_failed = false;
  // Cleared when a new design is loaded; keyed by layer names / via geometry.
  size_t _adjusted_via_count = 0;
  std::shared_ptr<FPDesignSource> _design_source;

  FPInterface() = default;
  FPInterface(const FPInterface& other) = delete;
  FPInterface(FPInterface&& other) = delete;
  ~FPInterface() = default;
  FPInterface& operator=(const FPInterface& other) = delete;
  FPInterface& operator=(FPInterface&& other) = delete;
  // function
  void validateMicronRanges(int32_t dbu);
  void extendStripesForVias(std::vector<PGSegment>& segments, size_t& adjusted);
  void inputMacroPlacement(const std::string& macro_place_file_path);
};

}  // namespace ifp
